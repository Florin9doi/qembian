// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// RHostBridgeChannel: the host-bridge channel API of hostbridge.h (RHostBridge) as inline code, for adaptation
// plug-ins that cannot link hostbridge.dll: code swapped into the ROM in place of an XIP module
// (tools/recovered/build.py: a blob whose imports may only be ROM exports, and hostbridge.dll is not in the ROM).
// Same calls, same semantics as RHostBridge (docs/hosted-eka2/host-bridge.md "As built"); only euser is needed.
// Shared helper: any ROM-swapped plug-in (power state, lights, vibra, ...) may include it.
#ifndef HOSTBRIDGE_INLINE_H
#define HOSTBRIDGE_INLINE_H

#include <e32std.h>
#include "hostbridge.h"

class RHostBridgeChannel : public RBusLogicalChannel
	{
public:
	inline TInt Open(const TDesC8& aService)
		{
		if (aService.Length() == 0 || aService.Length() > KHostBridgeMaxService)
			return KErrArgument;
		TInt r = User::LoadLogicalDevice(KHostBridgeLddFile);
		if (r != KErrNone && r != KErrAlreadyExists)
			return r;
		return DoCreate(KHostBridgeLddName, TVersion(KHostBridgeMajor, KHostBridgeMinor, KHostBridgeBuild), KNullUnit,
						NULL, &aService, EOwnerProcess);
		}
	// > 0: the request's id; < 0: an error, aStatus already completed with it
	inline TInt Request(TUint32 aOp, const TDesC8& aIn, TDes8* aOut, TRequestStatus& aStatus)
		{
		SHostBridgeRequestArgs a = { &aStatus, aOp, &aIn, aOut };
		aStatus = KRequestPending;
		TInt r = DoControl(EHbCtlRequest, &a);
		if (r < 0)
			{
			TRequestStatus* s = &aStatus;
			User::RequestComplete(s, r);
			}
		return r;
		}
	inline TInt Cancel(TInt aId) { return DoControl(EHbCtlCancel, (TAny*)aId); }
	inline void Notify(TDes8& aBuf, TRequestStatus& aStatus) { DoRequest(EHbReqNotify, aStatus, &aBuf); }
	inline void NotifyCancel() { DoCancel(EHbCancelNotify); }
	inline TInt State() { return DoControl(EHbCtlState); }
	};

#endif
