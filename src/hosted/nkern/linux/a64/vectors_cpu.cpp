// Hosted EKA2 nanokernel, Linux platform, arm64: exec calls. There is no guest (ARM) code in an arm64 process before the
// translator (hosted-arm64 P3): exec calls will come from the translated code through the guest/ interface (P2), which
// calls HostedExecCall (vectors.cpp) directly. Nothing to trap or patch here. Original work for qembian.
#include "nk_priv.h"

void LxCpuRetargetBTrace(TInt)
	{
	}

// the ARM build's svc trap and stub patcher (arm/vectors_cpu.cpp); no ARM code runs natively on this CPU
TInt HostedExecTrapInit(TLinAddr, TLinAddr)
	{
	return KErrNotSupported;
	}
