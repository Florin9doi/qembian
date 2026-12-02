// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The host-bridge API (docs/hosted-eka2/host-bridge.md): the channel interface between hostbridge.dll (RHostBridge,
// user side) and hostbridge.ldd, plus RHostBridge itself for adaptation plug-ins.
//
//   RHostBridge b;
//   b.Open(_L8("echo"));                        // one logical channel per open; KErrNotFound: no such service
//   TInt id = b.Request(op, in, out, status);   // > 0: the request's id; < 0: error (status completed with it)
//   b.Cancel(id);                               // completes it at once with KErrCancel; a late reply is dropped
//   b.Notify(buf, status);                      // host-initiated messages: buf = THostBridgeNotice + payload
//   b.NotifyCancel();  b.Close();               // closing (or the client's death) closes the service channel
//
// Without a daemon (none connected yet, or it went away): Open still succeeds (the channel is opened again when a daemon
// connects), requests complete with KErrNotReady, and outstanding requests complete with KErrNotReady when it goes.
#ifndef HOSTBRIDGE_H
#define HOSTBRIDGE_H

#include <e32cmn.h>

_LIT(KHostBridgeLddName, "HostBridge");			// the logical device (the LDD file is hostbridge.ldd)
_LIT(KHostBridgeLddFile, "hostbridge.ldd");
const TInt KHostBridgeMajor = 1, KHostBridgeMinor = 0, KHostBridgeBuild = 1;
const TInt KHostBridgeMaxPayload = 8192;			// HB_MAX_PAYLOAD
const TInt KHostBridgeMaxService = 32;				// HB_MAX_SERVICE

// the channel's interface (RBusLogicalChannel numbers)
enum THostBridgeControl { EHbCtlRequest = 1, EHbCtlCancel = 2, EHbCtlState = 3 };
enum THostBridgeRequest { EHbReqNotify = 0 };
enum THostBridgeCancel { EHbCancelNotify = 1 };

// EHbCtlRequest's argument
struct SHostBridgeRequestArgs
	{
	TRequestStatus* iStatus;
	TUint32 iOp;
	const TDesC8* iIn;			// may be NULL (no payload)
	TDes8* iOut;				// may be NULL (reply payload not wanted); a longer payload is cut: KErrOverflow
	};

// EHbCtlState's answer bits
enum { EHbStateConnected = 1, EHbStateOpen = 2 };

// what a completed Notify puts in front of the payload
struct THostBridgeNotice
	{
	TUint32 iOp;
	TInt32 iStatus;
	};

#ifndef __KERNEL_MODE__
#include <e32std.h>

class RHostBridge : public RBusLogicalChannel
	{
public:
	IMPORT_C static TInt LoadDriver();										// hostbridge.ldd (KErrAlreadyExists is fine)
	IMPORT_C TInt Open(const TDesC8& aService);								// loads the driver if needed
	IMPORT_C TInt Request(TUint32 aOp, const TDesC8& aIn, TDes8& aOut, TRequestStatus& aStatus);
	IMPORT_C TInt Request(TUint32 aOp, const TDesC8& aIn, TRequestStatus& aStatus);	// reply payload not wanted
	IMPORT_C TInt Cancel(TInt aId);
	IMPORT_C void Notify(TDes8& aBuf, TRequestStatus& aStatus);
	IMPORT_C void NotifyCancel();
	IMPORT_C TInt State();													// EHbState* bits, or an error
	};
#endif

#endif
