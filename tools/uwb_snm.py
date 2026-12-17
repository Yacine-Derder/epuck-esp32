"""Decode research SN1 and XR1 records without projecting pairwise data into a vector."""
import re
import zlib

UINT = (1 << 32)-1
DTU_METRES = 299792458/63897600000
SN_FIELDS = frozenset('v node kind a b cycle session plan seq dtu mm stamp age_ms queue_ms cal static ppb cond_ppb'.split())
XR_FIELDS = frozenset('v node kind a b op cycle plan rev boot seq stamp measured reported reply_us raw_mm mm valid cal'.split())


def decode_research(line):
    if not isinstance(line,str) or len(line)>318:
        raise ValueError('research record length')
    if line.startswith('SN2 '):
        return decode_dynamic(line[4:])
    prefix, *tokens = line.split(' ')
    if prefix not in ('SN1','XR1'):
        raise ValueError('research record prefix')
    values = {}
    for token in tokens:
        key, sep, value = token.partition('=')
        if not sep or not value or key in values:
            raise ValueError('research fields are missing or duplicated')
        values[key] = value
    if values.keys() != (SN_FIELDS if prefix=='SN1' else XR_FIELDS) or values['v']!='1':
        raise ValueError('research field set or version')

    def number(key,lo,hi):
        if not re.fullmatch(r'-?\d{1,10}',values[key]):
            raise ValueError(f'invalid research {key}')
        v = int(values[key])
        if not lo<=v<=hi:
            raise ValueError(f'research {key} outside bounds')
        return v

    def hexdigits(key,digits):
        if not re.fullmatch(r'[0-9A-Fa-f]{%d}' % digits, values[key]):
            raise ValueError(f'invalid research {key}')
        return values[key].upper()

    node,a,b = (number(k,1,254) for k in ('node','a','b'))
    if a==b:
        raise ValueError('duplicate measurement endpoints')
    common = dict(wire=prefix,node=node,initiator_node=a,responder_node=b,
                  cycle=number('cycle',0,UINT),sequence=number('seq',0,UINT),
                  timestamp_dtu=int(hexdigits('stamp',10),16),
                  schedule_fingerprint=hexdigits('plan',8),calibrated=bool(number('cal',0,1)))
    if prefix=='SN1':
        difference = values['kind']=='tdof'
        if (values['kind'] not in ('tof','tdof') or difference==(node in (a,b))):
            raise ValueError('SNM reporter and observation kind disagree')
        dtu = number('dtu',-64000 if difference else 0,64000)
        mm = number('mm',-301000 if difference else 0,301000)
        if abs(mm-dtu*DTU_METRES*1000)>3:
            raise ValueError('SNM units disagree')
        epoch = hexdigits('session',16)
        if int(epoch,16)==0:
            raise ValueError('missing SNM reference epoch')
        return dict(common,kind='snm_tdoa' if difference else 'snm_tof',epoch=epoch,
                    difference_dtu=dtu if difference else None,range_mm=mm,
                    age_ms=number('age_ms',0,4000)+number('queue_ms',0,1000),
                    stationary_anchors=bool(number('static',0,1)),clock_ppb=number('ppb',-81000,81000),
                    condition_ppb=number('cond_ppb',0,1000000000))
    kind = number('kind',1,4)
    if kind not in (1,2,4) or node not in (a,b):
        raise ValueError('accelerated range endpoints or class')
    epoch = hexdigits('boot',16)
    acquired, reported = (number(k,0,UINT) for k in ('measured','reported'))
    age = (reported-acquired)&UINT
    raw_mm, mm = (number(k,0,301000) for k in ('raw_mm','mm'))
    valid = bool(number('valid',0,1))
    if not int(epoch,16) or age>200 or (not valid and (raw_mm or mm)):
        raise ValueError('accelerated range validity or time')
    return dict(common,kind='research_ar_range' if kind==2 else 'research_inter_anchor_range',
                epoch=epoch,valid=valid and common['calibrated'],raw_range_mm=raw_mm,range_mm=mm,
                operation=number('op',0,31),schedule_revision=number('rev',1,UINT),
                reply_us=number('reply_us',2500,2500),acquisition_uptime_ms=acquired,
                reported_uptime_ms=reported,measurement_age_at_report_ms=age)


def decode_dynamic(body):
    if not re.fullmatch(r'[0-9A-Fa-f]{280}', body):
        raise ValueError('SN2 payload length or encoding')
    raw = bytes.fromhex(body)

    def value(start, count, *, signed=False):
        return int.from_bytes(raw[start:start+count], 'little', signed=signed)

    if raw[0] != 1 or raw[1] & ~7 or value(136,4) != zlib.crc32(raw[:136]):
        raise ValueError('SN2 version, flags or CRC')
    node, a, b = raw[2:5]
    differential, calibrated, recovery = (bool(raw[1] & bit) for bit in (1,2,4))
    if (not all(1 <= identity < 255 for identity in (node,a,b)) or a == b
            or (node in (a,b) if differential else node != a)):
        raise ValueError('SN2 reporter and endpoints')
    clocks = [value(offset,8) for offset in (5,13,21,29)]
    if not all(clocks) or (not differential and clocks[1] != clocks[3]):
        raise ValueError('SN2 boot and epoch provenance')
    cycles = [value(45+4*i,4) for i in range(4)]
    if (((cycles[2]-cycles[0]) & UINT) != 1 or ((cycles[3]-cycles[1]) & UINT) != 1
            or ((cycles[1]-cycles[0]) & UINT) not in (0,1)):
        raise ValueError('SN2 event cycle association')

    row_a = [value(81+5*i,5) for i in range(4)]
    row_b = [value(101+5*i,5) for i in range(4)]
    silent = [value(121+5*i,5) for i in range(3)]
    for row in [row_a,row_b]+([silent] if differential else []):
        local = [(stamp-row[0]) % (1 << 40) for stamp in row]
        if any(one >= two for one, two in zip(local,local[1:])) or local[-1] >= (1 << 39):
            raise ValueError('SN2 timestamp order')
    if not differential and any(silent):
        raise ValueError('SN2 active observation has silent timestamps')

    age, queue = value(61,2), value(63,2)
    dtu, mm, ppb, speed = [value(offset,4,signed=True) for offset in (65,69,73,77)]
    if (age>4000 or queue>1000 or not (-64000 if differential else 0) <= dtu <= 64000
            or abs(mm-dtu*DTU_METRES*1000)>3 or abs(ppb)>81000 or abs(speed)>21000):
        raise ValueError('SN2 units, bounds or freshness')
    epoch, boot_a, boot_b, local_boot = (f'{clock:016X}' for clock in clocks)
    return dict(wire='SN2',kind='snm_tdoa' if differential else 'snm_tof',
                model='reciprocal_affine',recovery=recovery,node=node,
                initiator_node=a,responder_node=b,cycle=cycles[3],event_cycles=cycles,
                epoch=epoch,anchor_boots=[boot_a,boot_b],local_boot=local_boot,
                sequence=value(41,4),schedule_fingerprint=f'{value(37,4):08X}',
                timestamp_dtu=silent[-1] if differential else row_a[-1],
                transmit_timestamp_dtu=row_b[-1],measurement_clock_node=b,
                acquisition_age_ms=age,queue_ms=queue,age_ms=age+queue,calibrated=calibrated,
                stationary_anchors=False,difference_dtu=dtu if differential else None,
                tof_dtu=dtu if not differential else None,range_mm=mm,clock_ppb=ppb,
                apparent_radial_mm_s=speed,timestamps=[row_a,row_b,silent] if differential else [row_a,row_b])
