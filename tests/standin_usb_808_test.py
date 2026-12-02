#!/usr/bin/env python3
"""The 808's USB and MobileCrash stand-ins (2026-12-02).

Regression: on the Pixel the 808's usbsvr (!usbman) died -1 about once a minute and was started again each time:
it loads otgdi.ldd (USB OTG) first, then usbsvr starts fdf.exe (the USB host stack), which loads usbhubdriver.ldd; the
hybrid ROM had neither (declared missing). mc_useragent died KERN-EXEC 0 without mobilecrashdriver.ldd. These tests
pin the profile and the stand-ins' protocol values to the SDK headers (d32otgdi.h/.inl, d32usbdi_hubdriver.h/.inl)
when the headers are present (build/epocroot, git-ignored)."""
import os, re, sys, tomllib, unittest

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INC = os.path.join(ROOT, 'build/epocroot/epoc32/include/platform')
PROFILE = os.path.join(ROOT, 'models/nokia-808-rm807/model.toml')
OTG = os.path.join(ROOT, 'src/standins/otgdi/otgdi.cpp')
HUB = os.path.join(ROOT, 'src/standins/usbhubdriver/usbhubdriver.cpp')
NEEDED = {'usbcc': 'usbcc.dll', 'eusbc': 'eusbc.ldd', 'otgdi': 'otgdi.ldd', 'usbhubdriver': 'usbhubdriver.ldd',
          'mobilecrashdriver': 'mobilecrashdriver.ldd'}


def enum_values(text, name):
    """the enumerators of enum NAME in a C++ header: {enumerator: value} (explicit values and plain increments)"""
    m = re.search(r'enum\s+%s\s*\{(.*?)\}' % name, text, re.S)
    if not m:
        raise AssertionError('enum %s not found' % name)
    body = re.sub(r'/\*.*?\*/', '', m.group(1), flags=re.S)
    body = re.sub(r'//[^\n]*', '', body)
    out, v = {}, -1
    for item in body.split(','):
        item = item.strip()
        if not item:
            continue
        if '=' in item:
            k, e = (s.strip() for s in item.split('=', 1))
            v = eval(re.sub(r'\b(E[A-Za-z]+)\b', lambda mm: str(out.get(mm.group(1), mm.group(1))), e))
        else:
            k, v = item, v + 1
        out[k] = v
    return out


def cpp_enum(path, name):
    return enum_values(open(path).read(), name)


class Profile(unittest.TestCase):
    def test_regression_usb_and_mobilecrash_standins_declared(self):
        """usbsvr's otgdi, fdf's usbhubdriver, the USB client (usbcc+eusbc) and MobileCrash: stand-ins, not gaps"""
        with open(PROFILE, 'rb') as f:
            prof = tomllib.load(f)
        names = {s['name'] for s in prof.get('standins', [])}
        missing = {d.lower() for d in prof['kernel']['missing_drivers']}
        for st, f in NEEDED.items():
            self.assertIn(st, names, st)
            self.assertNotIn(f, missing, f)

    def test_regression_modem_keys_stay_in_modem(self):
        """5fa82059 put the new stand-ins between [modem] and its comment: [modem]'s indications, sim_service_status
        and product_profile became keys of the last stand-in (the fake modem would lose its SIM indication)"""
        with open(PROFILE, 'rb') as f:
            prof = tomllib.load(f)
        for k in ('indications', 'sim_service_status', 'product_profile'):
            self.assertIn(k, prof['modem'], k)
        for st in prof['standins']:
            self.assertFalse(set(st) & {'indications', 'sim_service_status', 'product_profile'}, st['name'])

    def test_standin_sources_exist(self):
        for st in NEEDED:
            self.assertTrue([d for d in os.listdir(os.path.join(ROOT, 'src/standins'))
                             if os.path.exists(os.path.join(ROOT, 'src/standins', d, st + '.mmp'))], st)


@unittest.skipUnless(os.path.exists(os.path.join(INC, 'd32otgdi.h')), 'no SDK headers (build/epocroot)')
class Headers(unittest.TestCase):
    def test_otgdi_matches_d32otgdi(self):
        h = open(os.path.join(INC, 'd32otgdi.h')).read()
        inl = open(os.path.join(INC, 'd32otgdi.inl')).read()
        src = open(OTG).read()
        self.assertIn('_LIT( KDriverName, "USBOTGDRIVER" )', inl)
        self.assertIn('_LIT(KOtgName, "USBOTGDRIVER")', src)
        self.assertEqual(cpp_enum(OTG, 'TReq'), {**enum_values(h, 'TOtgRequest'), 'ENumReqs': 7})
        self.assertEqual(cpp_enum(OTG, 'TCtl'), enum_values(h, 'TOtgControl'))
        idpin, vbus, conn = enum_values(h, 'TOtgIdPin'), enum_values(h, 'TOtgVbus'), enum_values(h, 'TOtgConnection')
        states = enum_values(h, 'TOtgStateIndex')
        self.assertIn('KIdPinBPlug = %d;' % idpin['EIdPinBPlug'], src)
        self.assertIn('KVbusLow = %d;' % vbus['EVbusLow'], src)
        self.assertIn('KConnectionIdle = %d;' % conn['EConnectionIdle'], src)
        self.assertIn('KStateBIdle = 1 << %d;' % states['EStateIndexBIdle'], src)
        # the cancels follow the requests (otgdi.cpp: request = control - ECancelOtgEventRequest)
        ctl, req = enum_values(h, 'TOtgControl'), enum_values(h, 'TOtgRequest')
        for c, r in (('ECancelOtgEventRequest', 'EQueueOtgEventRequest'), ('ECancelOtgStateRequest', 'EQueueOtgStateRequest'),
                     ('ECancelOtgMessageRequest', 'EQueueOtgMessageRequest'),
                     ('ECancelOtgIdPinNotification', 'EQueueOtgIdPinNotification'),
                     ('ECancelOtgVbusNotification', 'EQueueOtgVbusNotification'),
                     ('ECancelOtgConnectionNotification', 'EQueueOtgConnectionNotification'),
                     ('ECancelOtgStateNotification', 'EQueueOtgStateNotification')):
            self.assertEqual(ctl[c] - ctl['ECancelOtgEventRequest'], req[r], c)

    def test_usbhubdriver_matches_d32usbdi_hubdriver(self):
        h = open(os.path.join(INC, 'd32usbdi_hubdriver.h')).read()
        inl = open(os.path.join(INC, 'd32usbdi_hubdriver.inl')).read()
        src = open(HUB).read()
        self.assertIn('_LIT(KDriverName,"USBHUBDRIVER")', inl)
        self.assertIn('TABLE_STUB_LDD("USBHUBDRIVER"', src)
        req, cancel = enum_values(h, 'TUsbHubDriverRequest'), enum_values(h, 'TUsbHubDriverCancel')
        # tablestub cancels by bit mask: the cancel value must be the request's bit
        self.assertEqual(cancel['ECancelWaitForBusEvent'], 1 << req['EWaitForBusEvent'])
        dev = enum_values(h, 'TUsbDeviceControl')
        for name in ('EOpen', 'EGetDeviceDescriptor', 'EGetConfigurationDescriptorSize', 'EGetConfigurationDescriptor',
                     'EGetStringDescriptor', 'EGetInterfaceToken', 'ESuspend', 'EResume'):
            self.assertIn('{0x%x, EReturn, KErrNotFound, 0, 0},\t// %s' % (dev[name], name), src, name)


if __name__ == '__main__':
    unittest.main()
