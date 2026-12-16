from pathlib import Path
import binascii
import unittest

from tools.uwb_collect import decode, Ordering


class MixedRadio(unittest.TestCase):
    def test_h743_producer_and_legacy(self):
        lines = (Path(__file__).parent / 'fixtures' / 'stage4-ar.txt').read_text().splitlines()
        for line, family in zip(lines, (0, 1, 2, 1), strict=True):
            row = decode(line)
            self.assertEqual((row['type'], row['radio'], row['remote_radio']), ('ar_range', 2, family))
            self.assertEqual(row['schedule_fingerprint'], 'CD303F83')
            self.assertTrue(row['valid'])
            self.assertEqual(row['node'], row['responder_node'])
            self.assertEqual(row['peer'], row['initiator_node'])
            self.assertGreater(row['range_mm'], 2000)
            self.assertLessEqual(row['measurement_age_at_report_ms'], 200)
            self.assertEqual(len(row['stamps']), 6)
            self.assertEqual(len(row['power']), 3)
            if line.startswith('AR2 '):
                self.assertTrue(row['calibrated'])
                order = Ordering()
                order.accept(row)
                self.assertEqual(order.accept(row)['sequence_status'], 'duplicate')
        original = lines[0]
        data = bytearray.fromhex(original[4:])
        data[1] = 3
        broken = 'AR2 ' + data.hex()
        with self.assertRaisesRegex(ValueError, 'CRC'):
            decode(broken)
        data[93:] = binascii.crc32(data[:93]).to_bytes(4, 'little')
        with self.assertRaisesRegex(ValueError, 'fields'):
            decode('AR2 ' + data.hex())
