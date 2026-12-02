// Posting (overlay) create checks of the Nokia C6-00's d_display.ldd (42.0.004), pure functions shared by the
// d_display stand-in and its host test (tests/posting_checks_test.py). Source: FUN_8012ba38, FUN_80133ebc,
// FUN_8012b880, FUN_8012b7d0 (docs/research/c6-posting-api.md section 3, docs/research/ngage-c6-bounce-kernexec3.md).
// Types: the includer defines TInt, TUint32, TInt16, TUint8 (Symbian e32def.h, or plain typedefs on the host).
#ifndef POSTING_CHECKS_H
#define POSTING_CHECKS_H

static const TInt KPostBufSize = 0xe1000;		// one posting buffer; also the byte limit of a source / crop

static inline TInt PostShort(const TUint32* aW, TInt aOff)
	{
	const TUint8* b = (const TUint8*)aW;
	return (TInt)(TInt16)(b[aOff] | (b[aOff + 1] << 8));
	}

// FUN_8012b7d0: bytes per pixel the driver counts for a format
static inline TInt PostBpp(TUint32 aFormat)
	{
	return aFormat == 0x1000004 ? 4 : aFormat == 0x1000001 ? 2 : aFormat == 0x1000002 ? 3 : 2;
	}

static inline TInt PostFormatKnown(TUint32 f)
	{
	return f == 0x1000001 || f == 0x1000002 || f == 0x1000004 || f == 0x1000110 || f == 0x1000120 || f == 0x1000210
		|| f == 0x1000220 || f == 0x2000110 || f == 0x2000120 || f == 0x2000210 || f == 0x2000220;
	}

// the source block (9 words: flags, type, width, height, format, {w5 shorts}, ...), in the driver's order:
// FUN_8012ba38 steps 5..9, then FUN_80133ebc. 0 or the driver's error.
static inline TInt PostCheckSrc(const TUint32* s)
	{
	TUint32 f = s[0];
	if (((f & 1) && (f & 2)) || !(f & 7) || ((f & 0x10) && (f & 0x20)) || !(f & 0x30) || ((f & 0x100) && (f & 0x200))
		|| !(f & 0x300) || ((f & 0x1000) && (f & 0x2000)) || !(f & 0x3000) || ((f & 1) && (f & 0x200)))
		return -2;
	if (s[1] != 1 && s[1] != 2 && s[1] != 4 && s[1] != 8 && s[1] != 0x10 && s[1] != 0x11)
		return -19;
	if ((TInt)s[2] > 0 && (TInt)s[3] > 0)
		{
		if ((TInt)(s[2] * s[3]) * PostBpp(s[4]) > KPostBufSize)
			return -40;
		if ((s[2] & 1) || (s[3] & 1))
			return -6;
		}
	if (!PostFormatKnown(s[4]))
		return -13;
	if ((s[5] & 0xffff) == 0 || (s[5] >> 16) == 0)
		return -41;
	TInt r = s[4] == 0x1000002 ? -4 : 0;			// FUN_80133ebc
	if (f & 4)
		r = -2;
	if ((f & 0x20) || !(f & 0x10) || (f & 2))
		return -2;
	return r;
	}

// the destination block (15 words): FUN_8012b880. aScreenW/H = the screen extents in the current orientation
// (the driver's S+0x64/+0x68, swapped on 90/270 changes). Layout: w0 dst given, +4 {x, w, y, h} shorts, crop at +0xc
// and +0x20 {x, w, y, h}, w6 rotation.
static inline TInt PostCheckDst(const TUint32* aSrc, const TUint32* aDst, TInt aScreenW, TInt aScreenH)
	{
	if (aDst[0] != 0 && (PostShort(aDst, 6) == 0 || PostShort(aDst, 10) == 0))
		return -43;
	TInt bpp = PostBpp(aSrc[4]);
	for (TInt c = 0; c < 2; ++c)
		{
		TInt o = c ? 0x20 : 0xc;
		TInt x = PostShort(aDst, o), w = PostShort(aDst, o + 2), y = PostShort(aDst, o + 4), h = PostShort(aDst, o + 6);
		if (w < 2 || h < 2 || (x & 1) || (w & 1) || (y & 1) || (h & 1) || x + w > (TInt)aSrc[2] || y + h > (TInt)aSrc[3])
			return -6;
		if (w * h * bpp > KPostBufSize)
			return -40;
		}
	if (aDst[6] > 3)
		return -13;
	if (aDst[0] != 0)
		{
		TInt x = PostShort(aDst, 4), w = PostShort(aDst, 6), y = PostShort(aDst, 8), h = PostShort(aDst, 10);
		if (w > aScreenW || x + w > aScreenW || h > aScreenH || y + h > aScreenH)
			return -40;							// KErrTooBig: e.g. a landscape destination on a portrait screen
		}
	return 0;
	}

#endif
