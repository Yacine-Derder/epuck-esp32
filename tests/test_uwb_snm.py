import unittest
import zlib

from tools.uwb_snm import decode_research

SNM = ('SN1 v=1 node=142 kind=tdof a=132 b=134 cycle=4 session=0000000000000001 plan=12345678 '
       'seq=6 dtu=-24 mm=-113 stamp=0000004444 age_ms=5 queue_ms=2 cal=1 static=1 ppb=90 cond_ppb=0')
XR = ('XR1 v=1 node=142 kind=2 a=132 b=142 op=1 cycle=4 plan=12345678 rev=1 boot=0000000000000002 '
      'seq=7 stamp=0000004444 measured=4294967290 reported=4 reply_us=2500 raw_mm=2365 mm=2365 valid=1 cal=1')


# Native production wire fixture spanning a 40-bit rollover.
SN2 = (
    'SN2 01077C7879E803000000000000E803000000000000E903000000000000EC03000000'
    '000000115A1CCA0100000000000000000000000100000001000000C40001008AFEFFFF25'
    'F9FFFFC832000019010000FCA7E5DBFF53A6F0EEFFFCA79DD50268A5A8E802E7B622DBFF'
    'FCB72DEEFFEA3FDDD402FC3FE8E70288B7D9D8FF146C95D202E37BA0E502CC1AD2C1'
)

class ResearchWireTest(unittest.TestCase):
    def test_research_data(self):
        self.assertEqual(decode_research(SNM)['difference_dtu'],-24)
        self.assertEqual(decode_research(SNM)['age_ms'],7)
        self.assertEqual(decode_research(XR)['measurement_age_at_report_ms'],10)
        self.assertEqual(decode_research(XR)['kind'],'research_ar_range')

    def test_fail_closed(self):
        for row in (SNM.replace('v=1','v=2'),SNM+' cal=1',SNM.replace('mm=-113','mm=113'),
                    SNM.replace('node=142','node=134'),XR.replace('valid=1','valid=0'),
                    XR.replace('reply_us=2500','reply_us=5'),XR.replace('reported=4','reported=1245')):
            with self.subTest(row=row), self.assertRaises(ValueError):
                decode_research(row)

    def test_dynamic_provenance_and_crc(self):
        row = decode_research(SN2)
        self.assertEqual((row['kind'],row['node'],row['difference_dtu']), ('snm_tdoa',124,-374))
        self.assertEqual(row['event_cycles'], [0,0,1,1])
        self.assertEqual(row['transmit_timestamp_dtu'], row['timestamps'][1][-1])
        self.assertEqual(row['timestamp_dtu'], row['timestamps'][2][-1])
        self.assertEqual(row['anchor_boots'], ['00000000000003E8','00000000000003E9'])
        self.assertEqual(row['age_ms'],197)
        bad = bytearray.fromhex(SN2[4:])
        bad[2] = bad[4]
        with self.assertRaisesRegex(ValueError,'CRC'):
            decode_research('SN2 '+bad.hex())
        bad[-4:] = zlib.crc32(bad[:-4]).to_bytes(4,'little')
        with self.assertRaisesRegex(ValueError,'endpoints'):
            decode_research('SN2 '+bad.hex())
