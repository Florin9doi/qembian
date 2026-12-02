#!/bin/sh
# Charge the N9's battery from USB under our kernel (docs/research/n9-hosted-808.md "Charging"). Method of
# github.com/smatkovi/n950-battery-rescue (N950; same chips on the N9 [verified 2026-12-02: +370 mA]): Nokia's bme
# daemon kicked the TWL5031 battery charger controller's watchdog (TWL i2c-0 0x4a reg 0xAA bit 1, self-clearing);
# without it the BCC raises the bq24153's CD pin within ~20 s and charging stops. Every 5 s: kick, then the
# bq24153 (i2c-1 0x6b): TMR_RST/EN_STAT, input 500 mA + TE + CE=0, 4.20 V, 650 mA charge / 100 mA termination,
# LOW_CHG off. Stops charging (CE=1) and exits below 0 C, above 45 C, above 4300 mV or when the bq27521 gauge
# (i2c-1 0x55) stops answering. Log: /tmp/charge.log (last line also in /tmp/battery.txt).
LOG=/tmp/charge.log; miss=0
off() { i2cset -f -y 1 0x6b 0x01 0x4c; echo "$(date +%T) charging OFF: $1" >> $LOG; }
while [ ! -e /tmp/charge.stop ]; do
	a=$(i2cget -f -y 0 0x4a 0xaa 2>/dev/null) && i2cset -f -y 0 0x4a 0xaa $(( a | 2 ))
	i2cset -f -y 1 0x6b 0x00 0xc0; i2cset -f -y 1 0x6b 0x01 0x48; i2cset -f -y 1 0x6b 0x02 0x8e
	i2cset -f -y 1 0x6b 0x04 0x19; i2cset -f -y 1 0x6b 0x05 0x04
	v=$(i2cget -f -y 1 0x55 0x0c w 2>/dev/null); c=$(i2cget -f -y 1 0x55 0x0e w 2>/dev/null); t=$(i2cget -f -y 1 0x55 0x0a w 2>/dev/null)
	s=$(i2cget -f -y 1 0x55 0x2c w 2>/dev/null)
	if [ -z "$v" ] || [ -z "$t" ]; then miss=$((miss + 1)); [ $miss -ge 3 ] && { off "gauge not answering"; exit 1; }; sleep 5; continue; fi
	miss=0; mv=$((v)); ma=$(( (c + 32768) % 65536 - 32768 )); tc=$(( t / 10 - 273 ))
	[ $tc -lt 0 ] || [ $tc -gt 45 ] && { off "temperature $tc C"; exit 1; }
	[ $mv -gt 4300 ] && { off "voltage $mv mV"; exit 1; }
	echo "$(date +%T) ${mv}mV ${ma}mA ${tc}C soc=$((s & 0xff))% bq=$(i2cget -f -y 1 0x6b 0)" > /tmp/battery.txt
	cat /tmp/battery.txt >> $LOG
	sleep 5
done
off "stopped (/tmp/charge.stop)"
