// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hbcameramap.h: the host-bridge `camera` protocol (docs/hostbridge/camera.md; tools/hostbridge/services/camera.py) as
// plain C++ with no Symbian types, so tests/hostbridge_camera_test.py compiles it on the host. Original work.
#ifndef HBCAMERAMAP_H
#define HBCAMERAMAP_H

namespace HbCamera
{
typedef unsigned char TU8;
typedef unsigned int TU32;

enum TOp
	{
	KOpInfo = 1, KOpReserve = 2, KOpRelease = 3, KOpVfStart = 4, KOpVfStop = 5, KOpVfFrame = 6, KOpCapture = 7,
	KOpCaptureRead = 8, KOpSet = 9
	};
enum TVfFormat { KVfXrgb8888 = 1, KVfRgb565 = 2 };
enum TCapFormat { KCapJpeg = 1, KCapXrgb8888 = 2 };
enum TSetKey
	{
	KSetZoom = 1, KSetDigitalZoom = 2, KSetFlash = 3, KSetExposure = 4, KSetWhiteBalance = 5, KSetBrightness = 6,
	KSetContrast = 7, KSetJpegQuality = 8
	};

const int KMaxPayload = 8192;
const int KFrameHeader = 16;                // VF_FRAME reply: seq, total, offset, 0
const int KMaxSizes = 8;                    // still / viewfinder sizes kept from INFO

inline TU32 Get32(const TU8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((TU32)p[3] << 24); }
inline void Put32(TU8* p, TU32 v) { p[0] = (TU8)v; p[1] = (TU8)(v >> 8); p[2] = (TU8)(v >> 16); p[3] = (TU8)(v >> 24); }

struct TSize2 { int iW, iH; };

struct TInfo
	{
	int iCount;                             // cameras the host has
	int iFacing;                            // 0 back, 1 front
	int iMount;                             // degrees
	int iStill;                             // sizes, largest first
	TSize2 iStillSize[KMaxSizes];
	int iVf;
	TSize2 iVfSize[KMaxSizes];
	};

// INFO reply -> TInfo; 0 ok, -6 (KErrArgument) when short or inconsistent. More than KMaxSizes sizes: the first ones.
inline int ParseInfo(const TU8* p, int len, TInfo& aInfo)
	{
	if (len < 16)
		return -6;
	aInfo.iCount = (int)Get32(p); aInfo.iFacing = (int)Get32(p + 4); aInfo.iMount = (int)Get32(p + 8);
	TU32 ns = Get32(p + 12);
	if (ns > 64 || len < (int)(16 + ns * 8 + 4))
		return -6;
	aInfo.iStill = ns > (TU32)KMaxSizes ? KMaxSizes : (int)ns;
	for (int i = 0; i < aInfo.iStill; i++)
		{ aInfo.iStillSize[i].iW = (int)Get32(p + 16 + 8 * i); aInfo.iStillSize[i].iH = (int)Get32(p + 20 + 8 * i); }
	const TU8* q = p + 16 + ns * 8;
	TU32 nv = Get32(q);
	if (nv > 64 || len < (int)(q - p + 4 + nv * 8))
		return -6;
	aInfo.iVf = nv > (TU32)KMaxSizes ? KMaxSizes : (int)nv;
	for (int i = 0; i < aInfo.iVf; i++)
		{ aInfo.iVfSize[i].iW = (int)Get32(q + 4 + 8 * i); aInfo.iVfSize[i].iH = (int)Get32(q + 8 + 8 * i); }
	return 0;
	}

// No camera on the host (count 0: libcamera missing or no sensor on the phone) or no answer (the daemon not up yet):
// the 808's camera app is pre-started at boot and dies KERN-EXEC 3 on an empty image-quality list when camera 0 has no
// still sizes or does not construct (cameraapp 0xdc2a, docs/hostbridge/camera.md "No camera on the host"). So camera 0
// always constructs, with these sizes (camera.py STILL_SIZES / VF_SIZES, what every host source reports), and Reserve
// asks the host again and fails KErrHardwareNotAvailable if it still has none: the app shows its own error screen.
const int KFallbackStill = 5;
const int KFallbackVf = 2;
inline void FallbackInfo(TInfo& aInfo)
	{
	static const int still[KFallbackStill][2] = { {2592, 1944}, {2048, 1536}, {1600, 1200}, {1280, 960}, {640, 480} };
	static const int vf[KFallbackVf][2] = { {640, 480}, {320, 240} };
	aInfo.iCount = 0; aInfo.iFacing = 0; aInfo.iMount = 270;
	aInfo.iStill = KFallbackStill;
	for (int i = 0; i < KFallbackStill; i++)
		{ aInfo.iStillSize[i].iW = still[i][0]; aInfo.iStillSize[i].iH = still[i][1]; }
	aInfo.iVf = KFallbackVf;
	for (int i = 0; i < KFallbackVf; i++)
		{ aInfo.iVfSize[i].iW = vf[i][0]; aInfo.iVfSize[i].iH = vf[i][1]; }
	}

// construction of camera aIndex after INFO answered aErr (0, -1 KErrNotFound: index >= the host's count, or another
// error: no daemon) with aStill sizes: 0 = the host's info, 1 = the fallback (camera 0 only), -1 = leave
// KErrNotSupported (a camera index the host does not have, as the original on a bad index)
inline int ConstructChoice(int aIndex, int aErr, int aStill)
	{
	if (aErr == 0 && aStill > 0)
		return 0;
	if (aIndex == 0)
		return 1;
	return -1;
	}

// the count the info plug-in reports (CCamera::CamerasAvailable): the host's when it answered (0 KErrNone or -1
// KErrNotFound with the count), at least 1 (camera 0 always exists for the app: FallbackInfo)
inline int ReportedCameras(int aHostErr, int aHostCount)
	{
	if ((aHostErr == 0 || aHostErr == -1) && aHostCount > 1)
		return aHostCount;
	return 1;
	}

struct TFrameChunk { TU32 iSeq, iTotal, iOffset; const TU8* iData; int iLen; };

// VF_FRAME reply -> chunk; 0 ok, -6 when short or past the frame's end
inline int ParseFrameChunk(const TU8* p, int len, TFrameChunk& aC)
	{
	if (len < KFrameHeader)
		return -6;
	aC.iSeq = Get32(p); aC.iTotal = Get32(p + 4); aC.iOffset = Get32(p + 8);
	aC.iData = p + KFrameHeader; aC.iLen = len - KFrameHeader;
	if (aC.iOffset > aC.iTotal || (TU32)aC.iLen > aC.iTotal - aC.iOffset)
		return -6;
	return 0;
	}

// the viewfinder size for a screen rectangle: the largest host size not wider/taller than the rectangle with the
// host's aspect, else the smallest; -1 when the host offered none
inline int PickVfSize(const TInfo& aInfo, int aW, int aH)
	{
	int best = -1, smallest = -1;
	for (int i = 0; i < aInfo.iVf; i++)
		{
		const TSize2& s = aInfo.iVfSize[i];
		if (smallest < 0 || s.iW * s.iH < aInfo.iVfSize[smallest].iW * aInfo.iVfSize[smallest].iH)
			smallest = i;
		if (s.iW <= aW && s.iH <= aH && (best < 0 || s.iW * s.iH > aInfo.iVfSize[best].iW * aInfo.iVfSize[best].iH))
			best = i;
		}
	return best >= 0 ? best : smallest;
	}

// copy rows of a frame chunk (tightly packed host rows of aRowBytes) into a destination with its own stride
// (a surface or bitmap); aOffset = the chunk's byte offset in the frame. Rows past aRows are ignored.
inline void CopyChunk(TU8* aDst, int aDstStride, int aRowBytes, int aRows, TU32 aOffset, const TU8* aSrc, int aLen)
	{
	while (aLen > 0)
		{
		int row = (int)(aOffset / (TU32)aRowBytes), col = (int)(aOffset % (TU32)aRowBytes);
		if (row >= aRows)
			return;
		int n = aRowBytes - col;
		if (n > aLen)
			n = aLen;
		TU8* d = aDst + row * aDstStride + col;
		for (int i = 0; i < n; i++)
			d[i] = aSrc[i];
		aSrc += n; aLen -= n; aOffset += n;
		}
	}
}
#endif
