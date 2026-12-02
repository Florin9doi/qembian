// Baseband channel adaptor interface (BCA) as rawip.dll loads it on the 808: a DLL whose ordinal 1 returns an
// MBcaFactory, whose NewBcaL returns an MBca. Not in the public Symbian^3 SDK v1.0.
// RECOVERED DECLARATION: bcatoisc.dll (Ghidra bcatoisc.dll.elf) ordinal 1 at 0x8087bd54; the factory's MBcaFactory
// vtable at 0x8087c134 (2 thunks -> 0x8087bd1c, 0x8087bd26); CBcaToIsc's MBca-in-CBcaToIsc vtable at 0x8087c1c4
// (10 thunks, slot order below) and the bodies they reach (status handling read from them). Option numbers are the
// ones rawip asks for [inferred: bcatoisc answers every Ioctl KErrNotSupported, so none is needed].
#ifndef RECOVERED_BCA_BCA_H
#define RECOVERED_BCA_BCA_H

#include <e32base.h>

class MBca
    {
public:
    virtual void Release() = 0;                                                  // slot 0: delete the BCA
    // slot 1: aChannelId is the PDP context's data channel name as rawip got it; complete aStatus when usable
    virtual void Open(TRequestStatus& aStatus, const TDesC& aChannelId) = 0;
    virtual void Close() = 0;                                                    // slot 2: synchronous, cancels all
    virtual void Shutdown(TRequestStatus& aStatus) = 0;                          // slot 3: orderly close
    virtual void Read(TRequestStatus& aStatus, TDes8& aBuf) = 0;                 // slot 4: one packet
    virtual void Write(TRequestStatus& aStatus, const TDesC8& aBuf) = 0;         // slot 5: one packet
    virtual void CancelRead() = 0;                                               // slot 6
    virtual void CancelWrite() = 0;                                              // slot 7
    virtual void Ioctl(TRequestStatus& aStatus, TUint aOptLevel, TUint aOptName, TDes8& aOpt) = 0; // slot 8
    virtual void CancelIoctl() = 0;                                              // slot 9
    };

class MBcaFactory
    {
public:
    virtual void Release() = 0;                                                  // slot 0: delete the factory
    virtual MBca* NewBcaL() = 0;                                                 // slot 1
    };

// ordinal 1 of a BCA DLL (rawip loads the DLL named by CommsDat ModemBearer.BCAStack, "BcaToIsc" on the 808)
typedef MBcaFactory* (*TNewBcaFactoryL)();

#endif
