"""Decode the checksummed Stage 7 host records. Native time is integer µs."""
import math
import re
import struct
import zlib

PREFIXES = ('LOC1 ', 'ARQ1 ', 'GAS1 ', 'GLP1 ')
_LENGTH = dict(LOC1=146, ARQ1=60, GAS1=52, GLP1=120)


def uint(wire, offset, size):
    return int.from_bytes(wire[offset:offset + size], 'little')


def floats(wire, offset, count):
    result = struct.unpack_from(f'<{count}f', wire, offset)
    if not all(map(math.isfinite, result)):
        raise ValueError('non-finite Stage 7 value')
    return list(result)


def covariance(upper, size):
    result = [[0.] * size for _ in range(size)]
    k = 0
    for i in range(size):
        for j in range(i, size):
            result[i][j] = result[j][i] = upper[k]
            k += 1
        if result[i][i] < 0:
            raise ValueError('negative Stage 7 covariance diagonal')
    return result


def sample(wire):
    sensor_type, status, calibration, flags, domain, reserved = wire[:6]
    sensor, robot, clock, boot, seq, stamp, adc, sigma = struct.unpack_from('<HIIIIQII', wire, 6)
    if (not all((sensor_type, sensor, robot, clock, boot)) or reserved or domain not in (1, 2, 3)
            or status > 3 or calibration > 2 or flags & ~15 or (status == 2 and not flags & 8)
            or (status in (0, 3) and flags & 8) or (flags & 2 and (not calibration or not flags & 8))):
        raise ValueError('invalid gas sample metadata')
    converted, = floats(wire, 40, 1)
    temperature, humidity = struct.unpack_from('<hH', wire, 44)
    if flags & 4 and not (-25000 <= temperature <= 25000 and humidity <= 10000):
        raise ValueError('invalid gas compensation metadata')
    return dict(robot=robot, sensor=sensor, sensor_type=sensor_type, sensor_status=status, calibration=calibration,
                clock=clock, boot=boot, timestamp_us=stamp, clock_domain=domain, sequence=seq,
                adc=adc if flags & 8 else None, time_sigma_us=None if sigma == 0xffffffff else sigma,
                synthetic=bool(flags & 1), converted=converted if flags & 2 else None,
                environment=dict(temperature_c=temperature / 100, humidity_pct=humidity / 100) if flags & 4 else None)


def decode_stage7(line):
    prefix, sep, payload = line.rstrip('\r\n').partition(' ')
    size = _LENGTH.get(prefix)
    if not size or not sep or len(payload) != 2 * size or not re.fullmatch('[0-9a-fA-F]+', payload):
        raise ValueError('invalid Stage 7 framing')
    wire = bytes.fromhex(payload)
    if zlib.crc32(wire[:-4]) != uint(wire, size - 4, 4):
        raise ValueError('Stage 7 CRC mismatch')
    if prefix == 'LOC1':
        quality, mode, node, robot, frame, boot, stamp, age = struct.unpack_from('<BBHIIIQI', wire)
        if quality not in (1, 2) or mode > 2 or not all((node, robot, frame, boot)):
            raise ValueError('invalid localization metadata')
        values = floats(wire, 34, 27)
        return dict(wire=prefix, kind='onboard_localization', node=node, robot=robot, frame=frame,
                    clock=robot, boot=boot, clock_domain=1, timestamp_us=stamp, quality=quality, mode=mode,
                    age_us=None if age == 0xffffffff else age, sources=wire[28], revision=uint(wire, 29, 3),
                    dropped=uint(wire, 32, 2), position=values[:3], velocity=values[3:6],
                    covariance=covariance(values[6:], 6))
    if prefix == 'ARQ1':
        valid, objective, quality, flags, rlr, alr, clock, boot, scored, intended, count, rejected, reasons, age, cost = (
            struct.unpack_from('<BBBBHHIIQQHBBII', wire))
        if (valid > 1 or objective > 6 or quality > 2 or not all((rlr, clock, boot)) or intended < scored
                or count + rejected > 10 or (valid and (not alr or alr == rlr or not flags & 1))):
            raise ValueError('invalid proposal metadata')
        score, info, reduction = floats(wire, 44, 3)
        return dict(wire=prefix, kind='shadow_ar_proposal', node=rlr, alr=alr, clock=clock, boot=boot,
                    clock_domain=1, timestamp_us=scored, intended_us=intended, valid=bool(valid), quality=quality,
                    objective=objective, flags=flags, reasons=reasons, candidate_count=count, rejected_count=rejected,
                    age_us=age, execution_us=cost, score=score, information=info, position_reduction=reduction)
    raw = sample(wire)
    if prefix == 'GAS1':
        return dict(wire=prefix, kind='raw_gas', **raw)
    clock, boot, stamp, frame, age = struct.unpack_from('<IIQII', wire, 48)
    quality = wire[76]
    if not all((clock, boot, frame)) or quality not in (1, 2) or any(wire[77:80]):
        raise ValueError('invalid gas position metadata')
    sigma, *position = floats(wire, 72, 1) + floats(wire, 80, 3)
    if sigma < 0:
        raise ValueError('invalid gas timestamp uncertainty')
    return dict(wire=prefix, kind='localized_gas', robot=raw['robot'], raw=raw, clock=clock, boot=boot,
                clock_domain=1, timestamp_us=stamp, frame=frame, age_us=None if age == 0xffffffff else age,
                quality=quality, time_sigma_us=sigma, position=position,
                covariance=covariance(floats(wire, 92, 6), 3))
