// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hwrmbridge: the part every plug-in shares: one active object per HWRM command, carrying it to the host bridge.
// Original work. inc/hwrmbridge.h has the contract.
#include <e32debug.h>
#include "hwrmbridge.h"

// ------------------------------------------------------------------ CBridgeCommand

CBridgeCommand::CBridgeCommand(MBridgeOwner& aOwner, TInt aCommandId, TUint8 aTransId)
	: CActive(EPriorityStandard), iOwner(aOwner), iCommandId(aCommandId), iTransId(aTransId), iReplyPtr(NULL, 0)
	{
	CActiveScheduler::Add(this);
	}

CBridgeCommand* CBridgeCommand::NewL(MBridgeOwner& aOwner, TInt aCommandId, TUint8 aTransId, const TDesC8& aData,
									 TInt aReplyMax)
	{
	CBridgeCommand* self = new (ELeave) CBridgeCommand(aOwner, aCommandId, aTransId);
	CleanupStack::PushL(self);
	self->iData = aData.AllocL();
	if (aReplyMax > 0)
		{
		self->iReply = HBufC8::NewL(aReplyMax);
		self->iReplyPtr.Set(self->iReply->Des());
		}
	CleanupStack::Pop(self);
	return self;
	}

CBridgeCommand::~CBridgeCommand()
	{
	Cancel();
	delete iData;
	delete iReply;
	}

void CBridgeCommand::Start(RHostBridge* aBridge, TInt aError)
	{
	iBridge = aBridge;
	if (!aBridge)
		{
		iStatus = KRequestPending;
		TRequestStatus* s = &iStatus;
		User::RequestComplete(s, aError);
		}
	else if (iReply)
		iId = aBridge->Request(iCommandId, *iData, iReplyPtr, iStatus);	// < 0: iStatus already completed with it
	else
		iId = aBridge->Request(iCommandId, *iData, iStatus);
	SetActive();
	}

void CBridgeCommand::RunL()
	{
	iId = 0;
	iOwner.CommandDone(this, iStatus.Int());	// deletes this: nothing may follow
	}

void CBridgeCommand::DoCancel()
	{
	// the LDD completes a cancelled request at once with KErrCancel (a late reply is dropped by id); a request that
	// never reached the bridge (completed by us or by Request's error) has nothing to cancel
	if (iBridge && iId > 0)
		iBridge->Cancel(iId);
	iId = 0;
	}

TInt CBridgeCommand::RunError(TInt /*aError*/)
	{
	return KErrNone;		// RunL does not leave (the owner traps HWRM's leaves)
	}

// ------------------------------------------------------------------ TBridgeCore

void TBridgeCore::Open(const TDesC8& aService)
	{
	iOpenError = iBridge.Open(aService);
	if (iOpenError != KErrNone)
		{
		TBuf<32> name;
		name.Copy(aService);
		RDebug::Print(_L("HWRMBRIDGE: %S: host bridge channel not opened (%d): every command answers it"), &name,
					  iOpenError);
		}
	}

void TBridgeCore::Close()
	{
	iPending.ResetAndDestroy();			// each destructor cancels its request: no answers
	if (iOpenError == KErrNone)
		iBridge.Close();
	iOpenError = KErrNotReady;
	}

void TBridgeCore::StartL(MBridgeOwner& aOwner, TInt aCommandId, TUint8 aTransId, const TDesC8& aData, TInt aReplyMax)
	{
	CBridgeCommand* c = CBridgeCommand::NewL(aOwner, aCommandId, aTransId, aData, aReplyMax);
	TInt r = iPending.Append(c);
	if (r != KErrNone)
		{
		delete c;
		User::Leave(r);
		}
	c->Start(iOpenError == KErrNone ? &iBridge : NULL, iOpenError);
	}

void TBridgeCore::Cancel(TUint8 aTransId)
	{
	for (TInt i = 0; i < iPending.Count(); ++i)
		if (iPending[i]->TransId() == aTransId)
			{
			CBridgeCommand* c = iPending[i];
			iPending.Remove(i);
			delete c;					// cancels its request: RunL never runs, so no answer
			return;
			}
	}

void TBridgeCore::Remove(CBridgeCommand* aCommand)
	{
	TInt i = iPending.Find(aCommand);
	if (i >= 0)
		iPending.Remove(i);
	}
