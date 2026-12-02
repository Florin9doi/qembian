// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The host bridge for kernel-side clients (docs/hosted-eka2/host-bridge.md "Kernel clients"): a driver of ours (first
// user: the WLAN LDD, src/standins/wlanldd, docs/hostbridge/wlan.md) opens a service channel without a user thread.
// Exported by hostbridge.ldd (ordinals 2..); the importer links VariantTarget(hostbridge,lib).
//
//   class DMine : public MHbKernClient { ... };
//   TUint32 h; HbKern::Open(_L8("wlan"), mine, h);   // waits for the daemon's answer (<= 3 s) like RHostBridge::Open;
//                                                    // KErrNone also without a daemon (opened again at HOSTUP)
//   HbKern::Lock(); HbKern::Request(h, op, payload, &id); HbKern::Unlock();
//
// Rules: every callback runs in the bridge's DFC thread with the bridge mutex held (HbKern::Lock is the same mutex,
// nestable: a callback may call Request/Cancel). Request/Cancel/Close need the mutex held by the caller, in a thread
// in a critical section (NKern::ThreadEnterCS). Request with aId == NULL wants no reply (the daemon may still send
// one: dropped). Payloads <= KHostBridgeMaxPayload. The first Open installs the bridge's logical device if nobody
// loaded hostbridge.ldd yet (Kern::InstallLogicalDevice).
#ifndef HOSTBRIDGE_KERN_H
#define HOSTBRIDGE_KERN_H

#include <kernel/kernel.h>

class MHbKernClient
	{
public:
	virtual void HbOpened(TInt aResult) = 0;							// the daemon answered OPEN (also after HOSTUP)
	virtual void HbReply(TUint32 aId, TInt aStatus, const TUint8* aPay, TUint32 aLen) = 0;
	virtual void HbNotice(TUint32 aOp, TInt aStatus, const TUint8* aPay, TUint32 aLen) = 0;
	virtual void HbHostDown() = 0;										// the daemon went: no reply will come
	};

class HbKern
	{
public:
	IMPORT_C static TInt Open(const TDesC8& aService, MHbKernClient& aClient, TUint32& aHandle);
	IMPORT_C static TInt Request(TUint32 aHandle, TUint32 aOp, const TUint8* aPay, TUint32 aLen, TUint32* aId);
	IMPORT_C static void Cancel(TUint32 aHandle, TUint32 aId);
	IMPORT_C static void Close(TUint32 aHandle);
	IMPORT_C static void Lock();
	IMPORT_C static void Unlock();
	IMPORT_C static TInt State();										// EHbState* bits (hostbridge.h)
	};

#endif
