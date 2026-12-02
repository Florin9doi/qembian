// Copyright (c) 2026 qembian contributors. Licensed under the Eclipse Public License v1.0.
//
// The publication rules of the HWRM power state plug-in (src/recovered/emadaptation/README.md "Values it publishes"),
// as plain C++ with no Symbian types, so that tests/hbpowerstate_test.py compiles and checks them on the host.
//   key 3 charging status: only when different from the last value sent
//   key 2 battery status:  on every reading that carries a known value (a repeated "low" re-triggers the note)
//   key 1 battery level:   only when different from the last value sent
//   order inside one update: 3, 2, 1; caches start at -1, so a first -1 is never sent (nothing before a value is known)
#ifndef HBPOWERSTATE_POWERRULES_H
#define HBPOWERSTATE_POWERRULES_H

namespace HbPower {

enum { KKeyLevel = 1, KKeyStatus = 2, KKeyCharging = 3 };

// what the plug-in pushes: the HWRM server's callback (NotifyStateChange) behind a small interface
class MSink
	{
public:
	virtual void Publish(unsigned aKey, int aValue) = 0;
	};

class TRules
	{
public:
	TRules() : iLevel(-1), iCharging(-1) {}
	// one reading {level 1..7 or -1, battery status 0..2 or -1, charging status -1..5}
	void Apply(int aLevel, int aStatus, int aCharging, MSink& aSink)
		{
		if (aCharging < -1 || aCharging > 5)
			aCharging = -1;
		if (aLevel != -1 && (aLevel < 1 || aLevel > 7))
			aLevel = -1;
		if (aCharging != iCharging)
			{
			iCharging = aCharging;
			aSink.Publish(KKeyCharging, aCharging);
			}
		if (aStatus >= 0 && aStatus <= 3)
			aSink.Publish(KKeyStatus, aStatus);
		if (aLevel != iLevel)
			{
			iLevel = aLevel;
			aSink.Publish(KKeyLevel, aLevel);
			}
		}
private:
	int iLevel, iCharging;
	};

} // namespace HbPower

#endif
