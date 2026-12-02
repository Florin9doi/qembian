// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// usbhubdriver.ldd stand-in (see tablestub.h): the USB host stack's hub driver (RUsbHubDriver, d32usbdi_hubdriver.h:
// device "USBHUBDRIVER") with no device on the bus, ever. The 808's fdf.exe (USB host Function Driver Framework, started
// by usbsvr when its OTG stack starts) loads "usbhubdriver" first and died -1 without it, and usbsvr's !usbman with it
// (2026-12-02, KIPC trace). Protocol: controls EStartHost 0 / EStopHost 1: KErrNone; request EWaitForBusEvent 0 stays
// pending (no attach, no detach); DoCancel(ECancelWaitForBusEvent = 1 = the request's bit) completes it KErrCancel.
// The per-device controls (RUsbDevice, 0x4000001 EOpen .. 0x400000a) answer KErrNotFound: there is no device handle
// [inferred: a handle only comes from an EDeviceAttached bus event, which never happens].
#include "tablestub.h"

static const SStubCtl KCtl[] =
	{
	{0x4000001, EReturn, KErrNotFound, 0, 0},	// EOpen
	{0x4000003, EReturn, KErrNotFound, 0, 0},	// EGetDeviceDescriptor
	{0x4000004, EReturn, KErrNotFound, 0, 0},	// EGetConfigurationDescriptorSize
	{0x4000005, EReturn, KErrNotFound, 0, 0},	// EGetConfigurationDescriptor
	{0x4000006, EReturn, KErrNotFound, 0, 0},	// EGetStringDescriptor
	{0x4000007, EReturn, KErrNotFound, 0, 0},	// EGetInterfaceToken
	{0x4000008, EReturn, KErrNotFound, 0, 0},	// ESuspend
	{0x4000009, EReturn, KErrNotFound, 0, 0},	// EResume
	};
TABLE_STUB_LDD("USBHUBDRIVER", KCtl, ETrue)
