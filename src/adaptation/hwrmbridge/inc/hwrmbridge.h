// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// hwrmbridge: our HWRM adaptation plug-ins (lights, vibra, haptics) over the host bridge (docs/hosted-eka2/
// host-bridge.md, docs/hostbridge/light.md, docs/hostbridge/haptics.md). Original work.
//
// Each plug-in only marshals: HWRM's command id is the bridge op, HWRM's payload is the request payload, unparsed; the
// daemon's service (tools/hostbridge/services/light.py, haptics.py) holds all state and decides the answer. Contracts
// the plug-ins keep (src/recovered/{lightsadaptation,vibraadaptation,hapticsadaptation}/README.md):
//   - exactly one ProcessResponseL per command, with HWRM's command id and transaction id, always asynchronous;
//   - none after CancelCommandL for that transaction;
//   - ProcessCommandL leaves only for a command id the resource does not have (and on out-of-memory);
//   - leaves out of ProcessResponseL are trapped and dropped.
//
// The interface declarations below are ours, laid out as HWRM reads them (+0 vptr {~D1, ~D0, Extension_,
// ProcessCommandL, CancelCommandL}, +4 ECom destructor key, +8 the callback).
#ifndef HWRMBRIDGE_H
#define HWRMBRIDGE_H

#include <e32base.h>
#include <ecom/ecom.h>
#include "hostbridge.h"

// ------------------------------------------------------------------ HWRM's side of the seam

// light/vibra plug-ins: ECom interface 0x10205028, the callback HWRM sets at +8 after NewL
class MHwrmBridgeCallback
	{
public:
	virtual void ProcessResponseL(TInt aCommandId, TUint8 aTransId, TDesC8& aData) = 0;
	virtual void EventL(TUint32 aIndicationId, TDesC8& aData) = 0;
	};

class CHwrmBridgeService : public CBase
	{
public:
	virtual ~CHwrmBridgeService() { REComSession::DestroyedImplementation(iDtorIdKey); }
	virtual void ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData) = 0;
	virtual void CancelCommandL(TUint8 aTransId, TInt aCommandId) = 0;
public:
	TUid iDtorIdKey;						// +4
	MHwrmBridgeCallback* iResponseCallback;	// +8
	};

// haptics plug-in: ECom interface 0x2001CBE4, the callback is NewL's argument
enum { KHwrmActuatorAny = 1, KHwrmActuatorDevice = 2 };		// THWRMLogicalActuators (S^3 SDK values)

class MHwrmBridgeHapticsCallback
	{
public:
	virtual void PluginEnabled(TInt aActuator, TBool aEnabled) = 0;
	virtual void ProcessResponseL(TInt aCommandId, TUint8 aTransId, const TDesC8& aData) = 0;
	};

class CHwrmBridgeHapticsService : public CBase
	{
public:
	virtual ~CHwrmBridgeHapticsService() { REComSession::DestroyedImplementation(iDtorIdKey); }
	virtual void ProcessCommandL(TInt aCommandId, TUint8 aTransId, TDesC8& aData) = 0;
	virtual void CancelCommandL(TUint8 aTransId, TInt aCommandId) = 0;
public:
	TUid iDtorIdKey;								// +4
	MHwrmBridgeHapticsCallback* iResponseCallback;	// +8
	};

// ------------------------------------------------------------------ the bridge side (src/bridgecore.cpp)

class CBridgeCommand;

class MBridgeOwner
	{
public:
	// the command's request finished (aStatus: the daemon's status, or KErrNotReady / KErrNotFound / ... from the
	// bridge). The core has already taken it out of its list; the owner answers HWRM and deletes it.
	virtual void CommandDone(CBridgeCommand* aCommand, TInt aStatus) = 0;
	};

// one HWRM command in flight: a bridge request (op = HWRM command id, payload = HWRM's data)
class CBridgeCommand : public CActive
	{
public:
	static CBridgeCommand* NewL(MBridgeOwner& aOwner, TInt aCommandId, TUint8 aTransId, const TDesC8& aData,
								TInt aReplyMax);
	~CBridgeCommand();
	// aBridge NULL: the channel did not open; the command completes with aError (still asynchronously)
	void Start(RHostBridge* aBridge, TInt aError);
	TInt CommandId() const { return iCommandId; }
	TUint8 TransId() const { return iTransId; }
	const TDesC8& Reply() const { return iReply ? (const TDesC8&)*iReply : (const TDesC8&)KNullDesC8; }
private:
	CBridgeCommand(MBridgeOwner& aOwner, TInt aCommandId, TUint8 aTransId);
	void RunL();
	void DoCancel();
	TInt RunError(TInt aError);
private:
	MBridgeOwner& iOwner;
	TInt iCommandId;
	TUint8 iTransId;
	TInt iId;						// the bridge request's id (> 0), else none
	RHostBridge* iBridge;
	HBufC8* iData;					// HWRM's payload, copied (HWRM's buffer is gone when ProcessCommandL returns)
	HBufC8* iReply;					// NULL: no reply payload wanted
	TPtr8 iReplyPtr;
	};

// the channel and the commands in flight; one per plug-in object
class TBridgeCore
	{
public:
	TBridgeCore() : iOpenError(KErrNotReady) {}
	void Open(const TDesC8& aService);			// never fails: an error is kept and answers every command
	void Close();								// cancels everything (no answers), closes the channel
	void StartL(MBridgeOwner& aOwner, TInt aCommandId, TUint8 aTransId, const TDesC8& aData, TInt aReplyMax);
	void Cancel(TUint8 aTransId);				// the oldest command of that transaction, if any; no answer after
	void Remove(CBridgeCommand* aCommand);
	TInt Pending() const { return iPending.Count(); }
private:
	RHostBridge iBridge;
	TInt iOpenError;
	RPointerArray<CBridgeCommand> iPending;
	};

#endif
