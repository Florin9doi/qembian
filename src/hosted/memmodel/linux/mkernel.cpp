// Hosted EKA2 port of memmodel/emul/win32/mkernel.cpp (EPL v1.0, Nokia; header above): class names kept,
// Win32 virtual memory calls through lxwin32.h (mmap/mprotect). Other changes are marked "hosted:".
// Copyright (c) 1994-2009 Nokia Corporation and/or its subsidiary(-ies).
// All rights reserved.
// This component and the accompanying materials are made available
// under the terms of the License "Eclipse Public License v1.0"
// which accompanies this distribution, and is available
// at the URL "http://www.eclipse.org/legal/epl-v10.html".
//
// Initial Contributors:
// Nokia Corporation - initial contribution.
//
// Contributors:
//
// Description:
// e32\memmodel\emul\win32\mkernel.cpp
// 
//

#include "memmodel.h"
#include "lxwin32.h"

EXPORT_C TInt Kern::FreeRamInBytes()
	{
	return MM::FreeMemory+MM::CacheMemory;
	}

/********************************************
 * Thread
 ********************************************/

TInt DThread::AllocateSupervisorStack()
	{
	return KErrNone;
	}

void DThread::FreeSupervisorStack()
	{
	}

// User stacks in user memory (hosted-arm64 P2, plan 3.3): the size the thread asked for (SStdEpocThreadCreateInfo,
// as the phone's memory models allocate it) at the top of a user-window reservation, the rest of the reservation below
// it unmapped (a guard: an overflow faults as on the phone). Until 2026-12-01 the host thread's own 128 KB stack was
// the user stack and the kernel ran on it too (the Win32 emulator's model). The user window keeps every user mapping
// below 0xC0000000, the translator's access boundary (p0-facts.md P0.6). RWX: the phone executes code from stacks (no XN
// for user data, P0.6 accprobe). Shared by all processes, as everything is in the one-process hosted machine.
// One page of slack below the size the thread asked for: the native engine's exec trampolines push 36 bytes on the user
// stack (the phone's svc path pushes none), so a thread that lives near its limit on the phone overflowed here.
// [hack] docs/hosted-eka2/arm64/hacks.md P2 (tmsserver TMSCallServer, 2026-12-01); remove when the trampolines save
// into the guest context instead.
static const TInt KStackSlack = 0x1000;

static TUint32 StackReservation(TInt aSize)
	{
	return (aSize + KStackSlack + 0x1000 + 0xffff) & ~0xffffu;	// slack, at least one guard page, 64 KB units
	}

TUint32 HostedUserStacks;		// live user stacks (tests)

TInt DThread::AllocateUserStack(TInt aSize, TBool)
	{
	TInt size = (aSize + 0xfff) & ~0xfff;
	if (size < 0x1000)
		size = 0x1000;
	TUint32 res = StackReservation(size);
	TUint8* base = (TUint8*)VirtualReserveUser(res, PAGE_NOACCESS);
	if (!base)
		return KErrNoMemory;
	TUint8* stack = base + res - size;
	if (!VirtualAlloc(stack - KStackSlack, size + KStackSlack, MEM_COMMIT, PAGE_EXECUTE_READWRITE))
		{
		VirtualFree(base, 0, MEM_RELEASE);
		return KErrNoMemory;
		}
	iUserStackRunAddress = (TLinAddr)stack;
	iUserStackSize = size;
	__e32_atomic_add_ord32(&HostedUserStacks, 1);
	return KErrNone;
	}

void DThread::FreeUserStack()
	{
	if (iUserStackRunAddress)
		{
		TUint32 res = StackReservation(iUserStackSize);
		VirtualFree((TAny*)(iUserStackRunAddress + iUserStackSize - res), 0, MEM_RELEASE);
		__e32_atomic_add_ord32(&HostedUserStacks, (TUint32)-1);
		}
	iUserStackRunAddress = 0;
	iUserStackSize = 0;
	}

TInt DWin32Thread::SetupContext(SThreadCreateInfo& )
	{
	iNThread.SetAddressSpace(iOwningProcess);
	return KErrNone;
	}

TBool Exc::IsMagic(TLinAddr /*anAddress*/)
//
// Return TRUE if anAddress is a 'magic' exception handling instruction
//
	{
	return EFalse;
	}

