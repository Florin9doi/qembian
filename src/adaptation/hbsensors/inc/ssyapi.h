// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The sensor server's SSY plug-in API as the 808's sensorserver.exe calls it. Not in the public SDK: declared from our
// own recovery of prxssy.dll (src/recovered/prxssy/inc/prxssy.h, README "SSY plug-in API": vtable slots and call
// sites read in the binary). Original work, no EPL code.
#ifndef HBSENSORS_SSYAPI_H
#define HBSENSORS_SSYAPI_H

#include <e32base.h>
#include <ecom/ecom.h>
#include <sensrvtypes.h>
#include <sensrvchannelinfo.h>
#include <sensrvproperty.h>

typedef RArray<TSensrvChannelId> RSensrvChannelList;

class MSsyChannelDataProvider;
class MSsyPropertyProvider;

// the server's side, passed to the factory (ECom construction parameter): slots 0..4
class MSsyCallback
	{
public:
	virtual void RegisterChannelsL(RSensrvChannelInfoList& aChannels) = 0;
	virtual void ChannelOpened(TSensrvChannelId aChannelId, TInt aError, MSsyChannelDataProvider* aDataProvider,
							   MSsyPropertyProvider* aPropertyProvider) = 0;
	virtual void ChannelClosed(TSensrvChannelId aChannelId) = 0;
	virtual void BufferFilled(TSensrvChannelId aChannelId, TInt aWritten, TUint8*& aNewBuffer, TInt& aNewSize) = 0;
	virtual void PropertyChanged(TSensrvChannelId aChannelId, const RSensrvChannelList& aAffected,
								 const TSensrvProperty& aProperty) = 0;
	};

class MSsyChannelDataProvider
	{
public:
	virtual void StartChannelDataL(TSensrvChannelId aChannelId, TUint8* aBuffer, TInt aCount) = 0;
	virtual void StopChannelDataL(TSensrvChannelId aChannelId) = 0;
	virtual void ForceBufferFilledL(TSensrvChannelId aChannelId) = 0;
	virtual void GetChannelDataProviderInterfaceL(TUid aInterfaceUid, TAny*& aInterface) = 0;
	};

class MSsyPropertyProvider
	{
public:
	virtual void CheckPropertyDependenciesL(TSensrvChannelId aChannelId, const TSensrvProperty& aProperty,
											RSensrvChannelList& aAffected) = 0;
	virtual void SetPropertyL(TSensrvChannelId aChannelId, const TSensrvProperty& aProperty) = 0;
	virtual void GetPropertyL(TSensrvChannelId aChannelId, TSensrvProperty& aProperty) = 0;
	virtual void GetAllPropertiesL(TSensrvChannelId aChannelId, RSensrvPropertyList& aList) = 0;
	virtual void GetPropertyProviderInterfaceL(TUid aInterfaceUid, TAny*& aInterface) = 0;
	};

// ECom interface 0x10205080. Vtable: dtor, deleting dtor, CBase::Extension_, slot 3 OpenChannelL, slot 4 CloseChannelL;
// the ECom destructor key at +4 (the server creates it with that offset)
class CSsyControl : public CBase
	{
public:
	~CSsyControl() { REComSession::DestroyedImplementation(iDtorIdKey); }
	virtual void OpenChannelL(TSensrvChannelId aChannelId) = 0;
	virtual void CloseChannelL(TSensrvChannelId aChannelId) = 0;
public:
	TUid iDtorIdKey;
	};

#endif
