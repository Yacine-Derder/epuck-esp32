"""Decode research SN1 and XR1 records without projecting pairwise data into a vector."""
import re

UINT = (1 << 32)-1
DTU_METRES = 299792458/63897600000
SN_FIELDS = frozenset('v node kind a b cycle session plan seq dtu mm stamp age_ms queue_ms cal static ppb cond_ppb'.split())
XR_FIELDS = frozenset('v node kind a b op cycle plan rev boot seq stamp measured reported reply_us raw_mm mm valid cal'.split())


def decode_research(line):
    if not isinstance(line,str) or len(line)>318:
        raise ValueError('research record length')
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
