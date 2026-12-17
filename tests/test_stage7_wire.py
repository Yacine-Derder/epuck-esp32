import struct
import unittest
import zlib

from tools.stage7_wire import decode_stage7


def gas_frame():
    payload = struct.pack('<BBBBBBHIIIIQIIfhH',
                          1, 2, 0, 13, 2, 0, 1, 14, 14, 90, 3, 2**42, 1122, 10, 0, -125, 5075)
    assert len(payload) == 48
    return 'GAS1 ' + (payload + struct.pack('<I', zlib.crc32(payload))).hex()


class Stage7WireTest(unittest.TestCase):
    def test_gas_domain_environment_and_invalid_crc(self):
        line = gas_frame()
        data = decode_stage7(line)
        self.assertEqual(data['timestamp_us'], 2**42)
        self.assertEqual(data['adc'], 1122)
        self.assertEqual(data['clock_domain'], 2)
        self.assertTrue(data['synthetic'])
        self.assertIsNone(data['converted'])
        self.assertEqual(data['environment'], dict(temperature_c=-1.25, humidity_pct=50.75))
        with self.assertRaises(ValueError):
            decode_stage7(line[:-2] + '00')
        with self.assertRaises(ValueError):
            decode_stage7('LOC1 ' + line[5:])
