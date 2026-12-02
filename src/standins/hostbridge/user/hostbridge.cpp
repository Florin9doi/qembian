// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hostbridge.dll: RHostBridge (hostbridge.h), the user side of hostbridge.ldd. docs/hosted-eka2/host-bridge.md.
#include <e32std.h>
#include "../hostbridge.h"

EXPORT_C TInt RHostBridge::LoadDriver()
	{
	TInt r = User::LoadLogicalDevice(KHostBridgeLddFile);
	return r == KErrAlreadyExists ? KErrNone : r;
	}

EXPORT_C TInt RHostBridge::Open(const TDesC8& aService)
	{
	if (aService.Length() == 0 || aService.Length() > KHostBridgeMaxService)
		return KErrArgument;
	TInt r = LoadDriver();
	if (r != KErrNone)
		return r;
	return DoCreate(KHostBridgeLddName, TVersion(KHostBridgeMajor, KHostBridgeMinor, KHostBridgeBuild), KNullUnit,
					NULL, &aService, EOwnerProcess);
	}


EXPORT_C TInt RHostBridge::Request(TUint32 aOp, const TDesC8& aIn, TDes8& aOut, TRequestStatus& aStatus)
	{
	SHostBridgeRequestArgs a = { &aStatus, aOp, &aIn, &aOut };
	aStatus = KRequestPending;
	TInt r = DoControl(EHbCtlRequest, &a);
	if (r < 0)
		{
		TRequestStatus* s = &aStatus;
		User::RequestComplete(s, r);
		}
	return r;
	}

EXPORT_C TInt RHostBridge::Request(TUint32 aOp, const TDesC8& aIn, TRequestStatus& aStatus)
	{
	SHostBridgeRequestArgs a = { &aStatus, aOp, &aIn, NULL };
	aStatus = KRequestPending;
	TInt r = DoControl(EHbCtlRequest, &a);
	if (r < 0)
		{
		TRequestStatus* s = &aStatus;
		User::RequestComplete(s, r);
		}
	return r;
	}

EXPORT_C TInt RHostBridge::Cancel(TInt aId)
	{
	return DoControl(EHbCtlCancel, (TAny*)aId);
	}

EXPORT_C void RHostBridge::Notify(TDes8& aBuf, TRequestStatus& aStatus)
	{
	DoRequest(EHbReqNotify, aStatus, &aBuf);
	}

EXPORT_C void RHostBridge::NotifyCancel()
	{
	DoCancel(EHbCancelNotify);
	}

EXPORT_C TInt RHostBridge::State()
	{
	return DoControl(EHbCtlState);
	}
