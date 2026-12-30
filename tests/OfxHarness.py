"""Isolated OFX test host; loads a candidate without installing or opening Resolve."""
import argparse
import ctypes as C
import json
import hashlib
import math
from pathlib import Path
import re
import struct
import threading

p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--plugin', required=True, type=Path)
p.add_argument('--sdk', required=True, type=Path)
p.add_argument('--output', required=True, type=Path)
args = p.parse_args()
P, I, D, S = C.c_void_p, C.c_int, C.c_double, C.c_char_p
PP = C.POINTER(P)
objects, callbacks, suites, buffers, fetches, messages, missing = {}, [], {}, [], [], [], []
params, clips, values = {}, {}, {}
extra_effects, instance_params = set(), {}

def handle(initial=None):
    value = len(objects) + 1
    objects[value] = initial or {}
    return value

def put(h, key, value):
    objects[h][key] = list(value) if isinstance(value, (list, tuple)) else [value]

def cb(types, fn, result=I):
    def guarded(*a):
        try:
            return fn(*a)
        except Exception as e:
            messages.append(f'callback error {fn.__name__}: {e}')
            return 1
    value = C.CFUNCTYPE(result, *types)(guarded)
    callbacks.append(value)
    return C.cast(value, P).value

def suite(name, functions):
    fields = re.findall(r'\(\*(\w+)\)', (args.sdk / (name + '.h')).read_text())
    cls = type(name + 'Suite', (C.Structure,), {'_fields_': [(f, P) for f in fields]})
    out = cls(**{f: functions.get(f, cb([], lambda: 5)) for f in fields})
    buffers.append(out)
    return C.addressof(out)

property_functions = {}
for label, typ in [('Pointer', P), ('String', S), ('Double', D), ('Int', I)]:
    def setter(h, key, index, value):
        array = objects[h].setdefault(key.decode(), [])
        while len(array) <= index:
            array.append(None)
        array[index] = value
        return 0
    def getter(h, key, index, out, typ=typ):
        array = objects[h].get(key.decode(), [])
        if not array:
            missing.append(key.decode())
        value = array[index] if index < len(array) else None
        out[0] = value if value is not None else (b'' if typ is S else 0)
        return 0
    def set_many(h, key, count, value, setter=setter):
        for i in range(count):
            setter(h, key, i, value[i])
        return 0
    def get_many(h, key, count, out, getter=getter, typ=typ):
        for i in range(count):
            getter(h, key, i, C.cast(C.byref(out.contents, i * C.sizeof(typ)), C.POINTER(typ)))
        return 0
    property_functions['propSet' + label] = cb([P, S, I, typ], setter)
    property_functions['propGet' + label] = cb([P, S, I, C.POINTER(typ)], getter)
    property_functions['propSet' + label + 'N'] = cb([P, S, I, C.POINTER(typ)], set_many)
    property_functions['propGet' + label + 'N'] = cb([P, S, I, C.POINTER(typ)], get_many)
def dimension(h, key, out):
    out[0] = len(objects[h].get(key.decode(), []))
    return 0
property_functions['propReset'] = cb([P, S], lambda h, key: (objects[h].pop(key.decode(), None), 0)[1])
property_functions['propGetDimension'] = cb([P, S, C.POINTER(I)], dimension)
suites[b'OfxPropertySuite', 1] = suite('ofxProperty', property_functions)

def same_handle(h, out):
    out[0] = h
    return 0
def define_param(h, kind, name, out):
    name = name.decode()
    value = handle({'OfxParamPropType': [kind], 'OfxPropName': [name.encode()],
                    'OfxParamPropSecret': [0]})
    params[name] = value
    out[0] = value
    return 0
def _inst_param(eff, pname):
    key = (eff, pname)
    if key not in instance_params:
        base = objects[params[pname]]
        cloned = {k: list(v) for k, v in base.items()}
        cloned['_owner_effect'] = [eff]
        instance_params[key] = handle(cloned)
    return instance_params[key]

def get_param(h, name, out, props):
    pname = name.decode()
    value = _inst_param(h, pname) if h in extra_effects else params[pname]
    out[0] = props[0] = value
    return 0
def param_value(h, out):
    kind = objects[h]['OfxParamPropType'][0]
    value = values.get(h, objects[h].get('OfxParamPropDefault', [0])[0])
    typ = D if kind == b'OfxParamTypeDouble' else S if kind == b'OfxParamTypeString' else I
    C.cast(out, C.POINTER(typ))[0] = value
    return 0
reentrant_changed = []
edit_blocks = []
instance_created = [False]
def param_set_value(h, raw):
    kind = objects[h]['OfxParamPropType'][0]
    if kind == b'OfxParamTypeString':
        values[h] = C.cast(raw, S).value if raw else b''
    elif kind == b'OfxParamTypeDouble':
        values[h] = struct.unpack('<d', struct.pack('<Q', raw))[0]
    else:
        values[h] = C.c_int(raw & 0xFFFFFFFF).value
    # Mirror real DaVinci Resolve: paramSetValue synchronously dispatches
    # OfxActionInstanceChanged(OfxChangePluginEdited) on the same thread.
    if instance_created[0]:
        pname = objects[h]['OfxPropName'][0]
        target_effect = objects[h].get('_owner_effect', [effect])[0]
        props = handle({
            'OfxPropName': [pname],
            'OfxPropType': [b'OfxTypeParameter'],
            'OfxPropChangeReason': [b'OfxChangePluginEdited'],
            'OfxPropTime': [0.],
            'OfxImageEffectPropRenderScale': [1., 1.],
        })
        st = entry(b'OfxActionInstanceChanged', target_effect, props, None)
        reentrant_changed.append((pname.decode(), st))
        assert st in (0, 14), f'Re-entrant OfxActionInstanceChanged failed for {pname.decode()}: status={st}'
    return 0
suites[b'OfxParameterSuite', 1] = suite('ofxParam', {
    'paramDefine': cb([P, S, S, PP], define_param),
    'paramGetHandle': cb([P, S, PP, PP], get_param),
    'paramSetGetPropertySet': cb([P, PP], same_handle),
    'paramGetPropertySet': cb([P, PP], same_handle),
    'paramGetValue': cb([P, P], param_value),
    'paramGetValueAtTime': cb([P, D, P], lambda h, time, out: param_value(h, out)),
    'paramSetValue': cb([P, C.c_uint64], param_set_value),
    'paramEditBegin': cb([P, S], lambda h, name: (edit_blocks.append(('begin', name.decode() if name else '')), 0)[1]),
    'paramEditEnd': cb([P], lambda h: (edit_blocks.append(('end', '')), 0)[1]),
})
w, h = 192, 128
source = (C.c_float * (w*h*4))()
destination = (C.c_float * (w*h*4))()
external = (C.c_float * (w*h*4))()
for y in range(h):
    for x in range(w):
        i = (y*w+x)*4
        for c in range(3):
            source[i+c] = .12+.65*((x*17+y*31+c*7)%83)/83
        source[i+3] = .75
buffers += [source, destination, external]
def define_clip(effect, name, out):
    name = name.decode()
    value = handle()
    for key, data in {'OfxPropName': name.encode(), 'OfxImageEffectPropPixelDepth': b'OfxBitDepthFloat',
        'OfxImageEffectPropComponents': b'OfxImageComponentRGBA', 'OfxImageEffectPropPreMultiplication': b'OfxImageAlphaUnPremultiplied',
        'OfxImageEffectPropFrameRate': 24., 'OfxImageEffectPropFrameRange': [0., 10000.],
        'OfxImagePropPixelAspectRatio': 1., 'OfxImageClipPropConnected': int(name != 'MotionVectors')}.items():
        put(value, key, data)
    clips[name] = value
    out[0] = value
    return 0
def get_clip(effect, name, out, props):
    out[0] = props[0] = clips[name.decode()]
    return 0
def image(clip, time, region, out):
    name = objects[clip]['OfxPropName'][0].decode()
    fetches.append([name, time])
    data = destination if name == 'Output' else external if name == 'MotionVectors' else source
    value = handle()
    for key, item in {'OfxPropType': b'OfxTypeImage', 'OfxImageEffectPropPixelDepth': b'OfxBitDepthFloat',
        'OfxImageEffectPropComponents': b'OfxImageComponentRGBA', 'OfxImageEffectPropPreMultiplication': b'OfxImageAlphaUnPremultiplied',
        'OfxImagePropBounds': [0, 0, w, h], 'OfxImagePropRegionOfDefinition': [0, 0, w, h],
        'OfxImagePropData': C.addressof(data), 'OfxImagePropRowBytes': w*16,
        'OfxImagePropPixelAspectRatio': 1., 'OfxImagePropField': b'OfxFieldNone',
        'OfxImageEffectPropRenderScale': [1., 1.], 'OfxImagePropUniqueIdentifier': f'{name}-{time}'.encode()}.items():
        put(value, key, item)
    out[0] = value
    return 0
suites[b'OfxImageEffectSuite', 1] = suite('ofxImageEffect', {
    'getPropertySet': cb([P, PP], same_handle), 'getParamSet': cb([P, PP], same_handle),
    'clipDefine': cb([P, S, PP], define_clip), 'clipGetHandle': cb([P, S, PP, PP], get_clip),
    'clipGetPropertySet': cb([P, PP], same_handle), 'clipGetImage': cb([P, D, P, PP], image),
    'clipReleaseImage': cb([P], lambda h: 0), 'abort': cb([P], lambda h: 0),
})
def allocate(owner, size, out):
    data = C.create_string_buffer(size)
    buffers.append(data)
    out[0] = C.addressof(data)
    return 0
suites[b'OfxMemorySuite', 1] = suite('ofxMemory', {'memoryAlloc': cb([P, C.c_size_t, PP], allocate), 'memoryFree': cb([P], lambda h: 0)})
def cpu_count(out):
    out[0] = 1
    return 0
suites[b'OfxMultiThreadSuite', 1] = suite('ofxMultiThread', {'multiThreadNumCPUs': cb([C.POINTER(C.c_uint)], cpu_count)})
msg = cb([P, S, S, S], lambda h, typ, name, text: (messages.append(text.decode()), 0)[1])
message_v1 = (P*1)(msg)
message_v2 = (P*3)(msg, msg, cb([P], lambda h: 0))
buffers += [message_v1, message_v2]
suites[b'OfxMessageSuite', 1] = C.addressof(message_v1)
suites[b'OfxMessageSuite', 2] = C.addressof(message_v2)
host_props = handle()
for key, item in {'OfxPropType': b'OfxTypeImageEffectHost', 'OfxPropName': b'com.saog.test.OfxHarness',
    'OfxPropLabel': b'Isolated test host', 'OfxImageEffectPropSupportedComponents': [b'OfxImageComponentRGBA'],
    'OfxImageEffectPropSupportedPixelDepths': [b'OfxBitDepthFloat'],
    'OfxImageEffectPropSupportedContexts': [b'OfxImageEffectContextFilter', b'OfxImageEffectContextGeneral'],
    'OfxImageEffectPropTemporalClipAccess': 1, 'OfxParamHostPropMaxParameters': 1000,
    'OfxParamHostPropMaxPages': 20, 'OfxParamHostPropPageRowColumnCount': [30, 2]}.items():
    put(host_props, key, item)
class Host(C.Structure):
    _fields_ = [('host', P), ('fetchSuite', P)]
host = Host(host_props, cb([P, S, I], lambda h, name, version: suites.get((name, version), 0), P))
class Plugin(C.Structure):
    _fields_ = [('api', S), ('apiVersion', I), ('identifier', S), ('major', C.c_uint), ('minor', C.c_uint), ('setHost', P), ('main', P)]
plugin_hash = hashlib.sha256(args.plugin.read_bytes()).hexdigest().upper()
dll = C.CDLL(str(args.plugin.resolve()))
dll.OfxGetPlugin.argtypes = [I]
dll.OfxGetPlugin.restype = C.POINTER(Plugin)
plugin = dll.OfxGetPlugin(0).contents
C.CFUNCTYPE(None, C.POINTER(Host))(plugin.setHost)(C.byref(host))
entry = C.CFUNCTYPE(I, S, P, P, P)(plugin.main)
def action(name, effect=None, inputs=None, outputs=None):
    status = entry(name.encode(), effect, inputs, outputs)
    assert status in (0, 14), (name, status, messages[-3:], fetches[-3:], sorted(set(missing)))
    return status
effect = handle()
put(effect, 'OfxPropType', b'OfxTypeImageEffect')
put(effect, 'OfxImageEffectPropContext', b'OfxImageEffectContextGeneral')
action('OfxActionLoad')
action('OfxActionDescribe', effect)
describe = handle({'OfxImageEffectPropContext': [b'OfxImageEffectContextGeneral']})
action('OfxImageEffectActionDescribeInContext', effect, describe)
af = objects[params['nrAntiFlickerMode']]
assert af['OfxParamPropChoiceOption'] == [b'Off', b'Static', b'Flow', b'Flow+', b'Low Frequency']
assert af['OfxParamPropDefault'] == [0]
# v0.5.0 / v0.6.0 clean UI, append-only flow choices & Option A compatibility checks
assert objects[params['nrColorSpace']]['OfxParamPropChoiceOption'] == [
    b'sRGB', b'Rec.709 (Gamma 2.4)', b'Rec.2020 PQ', b'Rec.2020 HLG', b'Linear Rec.709', b'Linear Rec.2020']
assert objects[params['nrModelPreset']]['OfxParamPropChoiceOption'] == [
    b'Automatic (DLL Default)', b'HT (Standard)', b'CC Small FP8 (Fast)']
assert objects[params['nrOpticalFlowMethod']]['OfxParamPropChoiceOption'] == [
    b'None', b'AMD FidelityFX', b'NVIDIA Optical Flow', b'Laminar DIS++', b'Laminar CPM-LK']
assert objects[params['nrOpticalFlowMethod']]['OfxParamPropDefault'] == [3]
assert objects[params['nrTemporalFlowMethod']]['OfxParamPropChoiceOption'] == [
    b'AMD FidelityFX', b'NVIDIA Optical Flow', b'Laminar DIS++', b'Laminar CPM-LK']
assert objects[params['nrTemporalFlowMethod']]['OfxParamPropDefault'] == [2]
assert objects[params['nrLaminarFlowQuality']]['OfxParamPropChoiceOption'] == [
    b'Fast', b'Balanced', b'Quality']
assert objects[params['nrLaminarFlowQuality']]['OfxParamPropDefault'] == [1]
assert 'nrApplyMagpie072Preset' in params
assert objects[params['nrSkinStructure']]['OfxParamPropDefault'] == [0.0]
assert objects[params['nrInferenceScale']]['OfxParamPropDefault'] == [100]
assert objects[params['nrSplitPosition']]['OfxParamPropDefault'] == [0.5]
assert len(objects[params['nrDiagnosticView']]['OfxParamPropChoiceOption']) == 8
for legacy_id in ('nrInputEncoding', 'nrPreset', 'nrPass2Preset', 'nrPass3Preset', 'nrShowAdvanced', 'nrMotionStatus'):
    assert legacy_id in params and objects[params[legacy_id]].get('OfxParamPropSecret') == [1], legacy_id
action('OfxActionCreateInstance', effect)
instance_created[0] = True
def change(name, value, reason=b'OfxChangeUserEdited'):
    values[params[name]] = value
    props = handle({'OfxPropName': [name.encode()], 'OfxPropType': [b'OfxTypeParameter'],
        'OfxPropChangeReason': [reason], 'OfxPropTime': [0.], 'OfxImageEffectPropRenderScale': [1., 1.]})
    action('OfxActionInstanceChanged', effect, props)
def get_val(name):
    h = params[name]
    return values.get(h, objects[h].get('OfxParamPropDefault', [0])[0])
# Non-user change reason on preset push button must be ignored
change('nrLaminarFlowQuality', 2)
change('nrApplyMagpie072Preset', 0, reason=b'OfxChangeTime')
assert get_val('nrModelPreset') == 0, 'Non-user reason should not apply Magpie preset'
assert get_val('nrLaminarFlowQuality') == 2
# Verify Magpie 0.7.2 Quick Preset PushButton applies all 12 expected settings
# under synchronous Resolve-style re-entrancy with 0 status=1 failures and edit blocks
reentrant_changed.clear()
edit_blocks.clear()
change('nrApplyMagpie072Preset', 0)
assert ('begin', 'Apply Magpie 0.7.2 Preset') in edit_blocks and ('end', '') in edit_blocks, edit_blocks
assert len(reentrant_changed) >= 10, f'Expected synchronous re-entrant InstanceChanged callbacks: {reentrant_changed}'
assert all(st in (0, 14) for _, st in reentrant_changed), reentrant_changed
assert get_val('nrModelPreset') == 2
assert get_val('nrAutoMask') == 1
assert get_val('nrUiCorrection') == 1
assert abs(get_val('nrSkinStructure') - 0.25) < 1e-6
assert abs(get_val('nrLowFrequency') - 1.25) < 1e-6
assert abs(get_val('nrChromaProtection') - 0.5) < 1e-6
assert abs(get_val('nrDarkProtection') - 0.75) < 1e-6
assert abs(get_val('nrHighlightProtection') - 1.0) < 1e-6
assert abs(get_val('nrCompression') - 0.1) < 1e-6
assert get_val('nrOpticalFlowMethod') == 3
assert get_val('nrLaminarFlowQuality') == 1
assert get_val('nrAntiFlickerMode') == 2
assert objects[params['nrLaminarFlowQuality']]['OfxParamPropSecret'] == [0]
# Verify legacy nrInputEncoding migration clears legacy param under synchronous re-entrancy (0 status=1)
reentrant_changed.clear()
values[params['nrInputEncoding']] = 3
change('nrColorSpace', 1)
assert get_val('nrInputEncoding') == 0, 'Legacy nrInputEncoding was not cleared on nrColorSpace change'
assert any(n == 'nrInputEncoding' and st in (0, 14) for n, st in reentrant_changed), reentrant_changed
change('nrColorSpace', 0)
# Restore neutral values for remaining tests
for k, v in (('nrModelPreset', 0), ('nrAutoMask', 0), ('nrUiCorrection', 0),
             ('nrSkinStructure', 0.0), ('nrLowFrequency', 1.0), ('nrChromaProtection', 0.0),
             ('nrDarkProtection', 0.0), ('nrHighlightProtection', 0.0), ('nrCompression', 0.0),
             ('nrAntiFlickerMode', 0)):
    change(k, v)
change('nrOpticalFlowMethod', 0)
change('nrAntiFlickerMode', 2)
assert objects[params['nrTemporalFlowMethod']]['OfxParamPropSecret'] == [0]
assert objects[params['nrLaminarFlowQuality']]['OfxParamPropSecret'] == [0]
change('nrTemporalFlowMethod', 1)
assert objects[params['nrNvidiaFlowQuality']]['OfxParamPropSecret'] == [0]
assert objects[params['nrLaminarFlowQuality']]['OfxParamPropSecret'] == [1]
change('nrTemporalFlowMethod', 2)
assert objects[params['nrLaminarFlowQuality']]['OfxParamPropSecret'] == [0]
def needed(time):
    out = handle()
    action('OfxImageEffectActionGetFramesNeeded', effect, handle({'OfxPropTime': [time]}), out)
    return objects[out]
af_needed = needed(10.)
assert any(v == [9., 10.] for v in af_needed.values()), af_needed
change('nrAntiFlickerMode', 1)
static_needed = needed(10.)
assert any(v == [10., 10.] for v in static_needed.values()), static_needed
def render(time):
    props = handle({'OfxPropTime': [time], 'OfxImageEffectPropRenderWindow': [0, 0, w, h],
        'OfxImageEffectPropRenderScale': [1., 1.], 'OfxImageEffectPropFieldToRender': [b'OfxFieldNone'],
        'OfxImageEffectPropInteractiveRenderStatus': [1], 'OfxImageEffectPropSequentialRenderStatus': [1]})
    action('OfxImageEffectActionRender', effect, props)
    out = list(destination)
    assert all(math.isfinite(v) for v in out)
    assert out[3::4] == list(source)[3::4]
    return out
outputs = []
for mode in range(5):
    change('nrAntiFlickerMode', mode)
    # External zero vectors provide a precise static correspondence while
    # exercising the Fusion connector and all temporal modes in the real OFX.
    change('nrExternalMotion', int(mode >= 2))
    put(clips['MotionVectors'], 'OfxImageClipPropConnected', int(mode >= 2))
    first, second = render(10.), render(11.)
    assert render(11.) == second, 'Repeated OFX render changed output'
    outputs.append({'Mode': mode, 'ChangedPixels': sum(a != b for a, b in zip(second, source))})
change('nrExternalMotion', 0)
change('nrAntiFlickerMode', 0)
render(20.)
warm = render(21.)
change('nrAntiFlickerMode', 1)
assert max(abs(a-b) for a, b in zip(render(21.), warm)) < 2e-6, 'Post-only AF change reran/reset NR'
change('nrAntiFlickerResponse', 120.)
assert max(abs(a-b) for a, b in zip(render(21.), warm)) < 2e-6, 'Response change reran/reset NR'
# NR None + internally estimated AF motion exercises the independent demand.
change('nrAntiFlickerMode', 2)
render(22.)
assert ['Source', 21.] in fetches, 'AF-only internal flow did not fetch its single reference'
assert objects[params['nrTemporalFlowMethod']]['OfxParamPropSecret'] == [0]
change('nrTemporalFlowMethod', 0)
assert objects[params['nrAmdFlowQuality']]['OfxParamPropSecret'] == [0]
render(22.)
change('nrTemporalFlowMethod', 1)
codec_outputs = []
for cs_idx, encoding in ((0, 1), (1, 4), (2, 3), (3, 5), (4, 2), (5, 6)):
    change('nrColorSpace', cs_idx)
    for i in range(w*h):
        for c in range(3):
            source[i*4+c] = (-.015 if c == 1 and i % 11 == 0 else 2.+(i % 71)/30) if encoding in (2, 6) else .12+.65*((i*17+c*7)%83)/83
    change('nrExternalMotion', 1)
    put(clips['MotionVectors'], 'OfxImageClipPropConnected', 1)
    for mode in (1, 2, 3, 4):
        change('nrAntiFlickerMode', mode)
        render(30.)
        value = render(31.)
        if encoding in (2, 6):
            assert max(value[0::4]) > 1, 'HDR superwhite was clipped'
        change('nrAntiFlickerMode', 0)
        raw_nr = render(31.)
        change('nrAntiFlickerMode', mode)
        cold = render(31.)
        if mode != 3:
            assert max(abs(a-b) for a, b in zip(cold, raw_nr)) < 2e-5, 'Cold AF changed the current NR correction'
        codec_outputs.append({'Encoding': encoding, 'Mode': mode, 'FiniteAndAlphaPreserved': True,
            'RawNrMinGreen': min(raw_nr[1::4]), 'TemporalMinGreen': min(value[1::4])})
# Verify HDR peakNits < referenceWhiteNits clamps cleanly without status=1 (M4)
change('nrColorSpace', 2)
change('nrExternalMotion', 0)
change('nrAntiFlickerMode', 0)
change('nrReferenceWhite', 500.)
change('nrPeakNits', 400.)
clamped_hdr = render(35.)
assert all(math.isfinite(v) for v in clamped_hdr), 'Clamped HDR render non-finite'
change('nrReferenceWhite', 203.)
change('nrPeakNits', 1000.)

# Verify Split View + Diagnostic View (bypasses AF)
change('nrColorSpace', 0)
change('nrExternalMotion', 0)
change('nrAntiFlickerMode', 0)
change('nrOutputView', 2)
change('nrSplitPosition', 0.5)
assert objects[params['nrSplitPosition']]['OfxParamPropSecret'] == [0]
split_out = render(40.)
assert split_out[0:3] == list(source)[0:3], 'Left side of Split View should match Original'
change('nrOutputView', 0)
change('nrDiagnosticView', 1)
diag_out = render(40.)
assert all(0.0 <= v <= 1.0 for i, v in enumerate(diag_out) if i % 4 != 3), 'Diagnostic view out of [0,1]'
change('nrDiagnosticView', 0)
change('nrResidualStrength', 0.)
assert render(11.) == list(source), 'Strength zero retains old correction'

# --- Real CUDA=1 OFX render regression test (reproduces Resolve Edit drag-out with NVOF + zero-copy) ---
change('nrResidualStrength', 1.)
nvcuda = C.WinDLL('nvcuda.dll')
assert nvcuda.cuInit(0) == 0
cu_dev = C.c_int()
assert nvcuda.cuDeviceGet(C.byref(cu_dev), 0) == 0
cu_ctx = P()
assert nvcuda.cuCtxCreate_v2(C.byref(cu_ctx), 0, cu_dev) == 0
cu_stream = P()
assert nvcuda.cuStreamCreate(C.byref(cu_stream), 0) == 0
nbytes = w * h * 16
d_src, d_dst = C.c_uint64(), C.c_uint64()
assert nvcuda.cuMemAlloc_v2(C.byref(d_src), C.c_size_t(nbytes)) == 0
assert nvcuda.cuMemAlloc_v2(C.byref(d_dst), C.c_size_t(nbytes)) == 0
assert nvcuda.cuMemcpyHtoD_v2(d_src, C.byref(source), C.c_size_t(nbytes)) == 0
cuda_mode = [True]
orig_image = image
def cuda_image(clip, time, region, out):
    if not cuda_mode[0]:
        return orig_image(clip, time, region, out)
    name = objects[clip]['OfxPropName'][0].decode()
    fetches.append([name, time])
    ptr = d_dst.value if name == 'Output' else d_src.value
    value = handle()
    for key, item in {'OfxPropType': b'OfxTypeImage', 'OfxImageEffectPropPixelDepth': b'OfxBitDepthFloat',
        'OfxImageEffectPropComponents': b'OfxImageComponentRGBA', 'OfxImageEffectPropPreMultiplication': b'OfxImageAlphaUnPremultiplied',
        'OfxImagePropBounds': [0, 0, w, h], 'OfxImagePropRegionOfDefinition': [0, 0, w, h],
        'OfxImagePropData': ptr, 'OfxImagePropRowBytes': w*16,
        'OfxImagePropPixelAspectRatio': 1., 'OfxImagePropField': b'OfxFieldNone',
        'OfxImageEffectPropRenderScale': [1., 1.], 'OfxImagePropUniqueIdentifier': f'cuda-{name}-{time}'.encode()}.items():
        put(value, key, item)
    out[0] = value
    return 0
# Patch clipGetImage in ImageEffectSuite for CUDA device pointers
ie_suite_ptr = suites[b'OfxImageEffectSuite', 1]
ie_fields = re.findall(r'\(\*(\w+)\)', (args.sdk / 'ofxImageEffect.h').read_text())
ie_cls = type('ofxImageEffectSuitePatch', (C.Structure,), {'_fields_': [(f, P) for f in ie_fields]})
ie_struct = ie_cls.from_address(ie_suite_ptr)
ie_struct.clipGetImage = cb([P, D, P, PP], cuda_image)

for flow_method in (3, 4, 2, 0):  # 3 = Laminar DIS++, 4 = Laminar CPM-LK, 2 = NVOF, 0 = None
    change('nrOpticalFlowMethod', flow_method)
    for t_offset in (0., 1.):  # Two sequential frames to exercise prevProxy reuse
        cuda_props = handle({'OfxPropTime': [50. + flow_method * 10. + t_offset],
            'OfxImageEffectPropRenderWindow': [0, 0, w, h],
            'OfxImageEffectPropRenderScale': [1., 1.], 'OfxImageEffectPropFieldToRender': [b'OfxFieldNone'],
            'OfxImageEffectPropInteractiveRenderStatus': [0], 'OfxImageEffectPropSequentialRenderStatus': [1],
            'OfxImageEffectPropCudaEnabled': [1], 'OfxImageEffectPropCudaStream': [cu_stream.value]})
        action('OfxImageEffectActionRender', effect, cuda_props)
        assert nvcuda.cuStreamSynchronize(cu_stream) == 0
        cuda_out = (C.c_float * (w * h * 4))()
        assert nvcuda.cuMemcpyDtoH_v2(C.byref(cuda_out), d_dst, C.c_size_t(nbytes)) == 0
        assert all(math.isfinite(v) for v in cuda_out), f'CUDA flow={flow_method} non-finite output'
        assert list(cuda_out)[3::4] == list(source)[3::4], f'CUDA flow={flow_method} alpha modified'

# Exercise CUDA=1 + GPU-native Flow (both Laminar DIS++ and NVIDIA) + GPU Anti-flicker (Flow+)
# including repeated-frame determinism (no double EMA accumulation) and paused detail tweak!
def render_cuda(time_val):
    cuda_props = handle({'OfxPropTime': [time_val], 'OfxImageEffectPropRenderWindow': [0, 0, w, h],
        'OfxImageEffectPropRenderScale': [1., 1.], 'OfxImageEffectPropFieldToRender': [b'OfxFieldNone'],
        'OfxImageEffectPropInteractiveRenderStatus': [0], 'OfxImageEffectPropSequentialRenderStatus': [1],
        'OfxImageEffectPropCudaEnabled': [1], 'OfxImageEffectPropCudaStream': [cu_stream.value]})
    action('OfxImageEffectActionRender', effect, cuda_props)
    assert nvcuda.cuStreamSynchronize(cu_stream) == 0
    cuda_out = (C.c_float * (w * h * 4))()
    assert nvcuda.cuMemcpyDtoH_v2(C.byref(cuda_out), d_dst, C.c_size_t(nbytes)) == 0
    out_list = list(cuda_out)
    assert all(math.isfinite(v) for v in out_list), f'CUDA AF time={time_val} non-finite output'
    assert out_list[3::4] == list(source)[3::4], f'CUDA AF time={time_val} alpha modified'
    return out_list

for flow_idx, base_t in ((3, 90.), (2, 110.)):  # 3 = Laminar DIS++, 2 = NVIDIA
    change('nrOpticalFlowMethod', flow_idx)
    change('nrAntiFlickerMode', 3)  # Flow+
    change('nrAntiFlickerStrength', 0.8)
    change('nrResidualStrength', 1.0)
    render_cuda(base_t)
    second_cuda = render_cuda(base_t + 1.)
    repeat_cuda = render_cuda(base_t + 1.)
    assert repeat_cuda == second_cuda, f'CUDA flow={flow_idx} Flow+ repeated render changed output'
    change('nrResidualStrength', 0.5)
    tweaked_cuda = render_cuda(base_t + 1.)
    assert tweaked_cuda != second_cuda, f'CUDA flow={flow_idx} Flow+ paused detail edit had no effect'
    change('nrResidualStrength', 1.0)
change('nrAntiFlickerMode', 0)

# Verify CUDA=1 parameter tweaks (nrLowFrequency, nrPass2*, nrApplyMagpie072Preset) render cleanly
# with repeated-frame determinism and zero re-entrant InstanceChanged failures.
change('nrOpticalFlowMethod', 3)
change('nrPassCount', 1)  # 2 Passes
render_cuda(130.)
lf_base = render_cuda(131.)
change('nrLowFrequency', 1.35)
lf_tweaked = render_cuda(131.)
assert render_cuda(131.) == lf_tweaked, 'CUDA nrLowFrequency repeated render non-deterministic'
change('nrPass2Intensity', 0.65)
p2_tweaked = render_cuda(131.)
assert render_cuda(131.) == p2_tweaked, 'CUDA nrPass2Intensity repeated render non-deterministic'
change('nrPassCount', 0)
change('nrLowFrequency', 1.0)
reentrant_changed.clear()
change('nrApplyMagpie072Preset', 0)
assert all(st in (0, 14) for _, st in reentrant_changed), reentrant_changed
preset_f1 = render_cuda(140.)
preset_f2 = render_cuda(141.)
assert render_cuda(141.) == preset_f2, 'CUDA Apply Magpie 0.7.2 Preset repeated render non-deterministic'
change('nrAntiFlickerMode', 0)

# --- 6-Instance Concurrent OFX Multi-Instance LRU + Preset + Off-CUDA-Thread Destroy Test ---
def create_multi_instance():
    eff = handle()
    put(eff, 'OfxPropType', b'OfxTypeImageEffect')
    put(eff, 'OfxImageEffectPropContext', b'OfxImageEffectContextGeneral')
    extra_effects.add(eff)
    action('OfxActionCreateInstance', eff)
    return eff

def change_inst(eff, name, value, reason=b'OfxChangeUserEdited'):
    ph = _inst_param(eff, name)
    values[ph] = value
    props = handle({'OfxPropName': [name.encode()], 'OfxPropType': [b'OfxTypeParameter'],
        'OfxPropChangeReason': [reason], 'OfxPropTime': [0.], 'OfxImageEffectPropRenderScale': [1., 1.]})
    action('OfxActionInstanceChanged', eff, props)

def get_val_inst(eff, name):
    ph = _inst_param(eff, name)
    return values.get(ph, objects[ph].get('OfxParamPropDefault', [0])[0])

def render_cuda_inst(eff, time_val):
    cuda_props = handle({'OfxPropTime': [time_val], 'OfxImageEffectPropRenderWindow': [0, 0, w, h],
        'OfxImageEffectPropRenderScale': [1., 1.], 'OfxImageEffectPropFieldToRender': [b'OfxFieldNone'],
        'OfxImageEffectPropInteractiveRenderStatus': [0], 'OfxImageEffectPropSequentialRenderStatus': [1],
        'OfxImageEffectPropCudaEnabled': [1], 'OfxImageEffectPropCudaStream': [cu_stream.value]})
    action('OfxImageEffectActionRender', eff, cuda_props)
    assert nvcuda.cuStreamSynchronize(cu_stream) == 0
    cuda_out = (C.c_float * (w * h * 4))()
    assert nvcuda.cuMemcpyDtoH_v2(C.byref(cuda_out), d_dst, C.c_size_t(nbytes)) == 0
    out_list = list(cuda_out)
    assert all(math.isfinite(v) for v in out_list), f'Multi-instance CUDA time={time_val} non-finite'
    assert out_list[3::4] == list(source)[3::4], f'Multi-instance CUDA time={time_val} alpha modified'
    return out_list

src_list = list(source)
multi_effects = [create_multi_instance() for _ in range(6)]
for idx, eff in enumerate(multi_effects):
    reentrant_changed.clear()
    change_inst(eff, 'nrApplyMagpie072Preset', 0)
    assert len(reentrant_changed) >= 10 and all(st in (0, 14) for _, st in reentrant_changed), (idx, reentrant_changed)
    assert get_val_inst(eff, 'nrModelPreset') == 2
    assert get_val_inst(eff, 'nrOpticalFlowMethod') == 3
    assert get_val_inst(eff, 'nrAntiFlickerMode') == 2
    render_cuda_inst(eff, 200. + idx * 10.)
    out2 = render_cuda_inst(eff, 201. + idx * 10.)
    mean_abs = sum(abs(a - b) for i, (a, b) in enumerate(zip(out2, src_list)) if i % 4 != 3) / (w * h * 3)
    assert mean_abs > 1e-4, f'Multi-instance {idx} produced near-zero delta: {mean_abs}'

# Cycle back to evicted instances 0 and 1 (exercising real InstanceRegistry + evictIdlePeers(2) re-hydration)
change_inst(multi_effects[0], 'nrResidualStrength', 0.85)
change_inst(multi_effects[0], 'nrResidualStrength', 1.0)
for idx, base_t in ((0, 300.), (1, 310.)):
    render_cuda_inst(multi_effects[idx], base_t)
    rehydrated = render_cuda_inst(multi_effects[idx], base_t + 1.)
    mean_abs = sum(abs(a - b) for i, (a, b) in enumerate(zip(rehydrated, src_list)) if i % 4 != 3) / (w * h * 3)
    assert mean_abs > 1e-4, f'Rehydrated instance {idx} produced near-zero delta: {mean_abs}'

for eff in multi_effects[:-1]:
    action('OfxActionDestroyInstance', eff)
# Destroy final instance on a UI-style background thread with no CUDA context bound (deferred CUDA cleanup)
ui_destroy_err = []
def _destroy_on_ui_thread():
    try:
        action('OfxActionDestroyInstance', multi_effects[-1])
    except Exception as exc:
        ui_destroy_err.append(exc)
t_destroy = threading.Thread(target=_destroy_on_ui_thread)
t_destroy.start()
t_destroy.join(timeout=15.0)
assert not t_destroy.is_alive(), 'UI-thread OfxActionDestroyInstance hung (>15s)'
assert not ui_destroy_err, f'UI-thread OfxActionDestroyInstance failed: {ui_destroy_err}'

cuda_mode[0] = False
nvcuda.cuMemFree_v2(d_dst)
nvcuda.cuMemFree_v2(d_src)
nvcuda.cuStreamDestroy_v2(cu_stream)
nvcuda.cuCtxDestroy_v2(cu_ctx)

action('OfxActionDestroyInstance', effect)
action('OfxActionUnload')
# Verify real Windows DLL unload (FreeLibrary -> DllMain DLL_PROCESS_DETACH) + clean reload cycle
# (exercises P0-6 ParallelRows loader-lock safety + drainDeferredCleanupsOnUnload)
kernel32 = C.WinDLL('kernel32', use_last_error=True)
kernel32.FreeLibrary.argtypes = [P]
kernel32.FreeLibrary.restype = C.c_int
assert kernel32.FreeLibrary(P(dll._handle)) != 0, f'FreeLibrary failed: {C.get_last_error()}'
dll_reload = C.CDLL(str(args.plugin.resolve()))
dll_reload.OfxGetPlugin.argtypes = [I]
dll_reload.OfxGetPlugin.restype = C.POINTER(Plugin)
plugin_reload = dll_reload.OfxGetPlugin(0).contents
C.CFUNCTYPE(None, C.POINTER(Host))(plugin_reload.setHost)(C.byref(host))
entry_reload = C.CFUNCTYPE(I, S, P, P, P)(plugin_reload.main)
def action_reload(name, eff=None, inputs=None, outputs=None):
    st = entry_reload(name.encode(), eff, inputs, outputs)
    assert st in (0, 14), (name, st, messages[-3:])
    return st
reload_effect = handle()
put(reload_effect, 'OfxPropType', b'OfxTypeImageEffect')
put(reload_effect, 'OfxImageEffectPropContext', b'OfxImageEffectContextGeneral')
action_reload('OfxActionLoad')
action_reload('OfxActionDescribe', reload_effect)
reload_desc = handle({'OfxImageEffectPropContext': [b'OfxImageEffectContextGeneral']})
action_reload('OfxImageEffectActionDescribeInContext', reload_effect, reload_desc)
extra_effects.add(reload_effect)
action_reload('OfxActionCreateInstance', reload_effect)
action_reload('OfxActionDestroyInstance', reload_effect)
action_reload('OfxActionUnload')
assert kernel32.FreeLibrary(P(dll_reload._handle)) != 0, f'Reload FreeLibrary failed: {C.get_last_error()}'
assert hashlib.sha256(args.plugin.read_bytes()).hexdigest().upper() == plugin_hash, 'Candidate changed during verification'
report = {'Host': 'Isolated Python OFX suite harness', 'Plugin': str(args.plugin.resolve()), 'PluginSHA256': plugin_hash,
    'DescriptorAndInstancePassed': True, 'FiveChoicesDefaultOff': True,
    'AfOnlyFlowQualityVisibilityPassed': True, 'FrameDependenciesBoundedToOnePrevious': True,
    'ActualCandidateOfxRenderPassed': True, 'DuplicateExact': True, 'ZeroStrengthExact': True,
    'PostOnlyAfChangesPreserveNrOutput': True, 'InternalFlowWithNrNonePassed': True,
    'AfOnlyAmdAndNvidiaFlowPassed': True,
    'SixEncodingsFourModesRealNrPassed': True, 'MultiInstanceSixConcurrentPassed': True,
    'UnloadReloadCleanPassed': True, 'CodecOutputs': codec_outputs,
    'Outputs': outputs, 'Fetches': fetches, 'Messages': messages,
    'ResolveLaunched': False, 'NativeResolveInspectorOrExportTested': False}
args.output.parent.mkdir(parents=True, exist_ok=True)
args.output.write_text(json.dumps(report, indent=2), encoding='utf-8')
evidence = {'PluginSHA256': plugin_hash,
    'ParameterReportFile': args.output.name,
    'ParameterReportSHA256': hashlib.sha256(args.output.read_bytes()).hexdigest().upper(),
    'ParameterProofKind': 'IndependentOFXSuiteHost', 'StandaloneDescriptorAndRenderPassed': True,
    'NativeParameterRoundTripPassed': False, 'NativePreviewRenderObserved': False,
    'NativeTimelineNRExportAccepted': False}
(args.output.parent / 'host-evidence.json').write_text(json.dumps(evidence, indent=2), encoding='utf-8')
print(json.dumps({k: v for k, v in report.items() if k not in ('Fetches', 'Messages', 'CodecOutputs')}, indent=2))
