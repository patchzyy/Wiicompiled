"""writes the helper sources from the runtime's own headers: generate.py <runtime/include> <out folder>

nothing in here depends on a game, so the helpers are compiled once per sdk."""
import re
import sys
from pathlib import Path

INCLUDE, OUT = Path(sys.argv[1]), Path(sys.argv[2])
PARTS = 6


def write(name, text):
    path = OUT / name
    path.parent.mkdir(parents=True, exist_ok=True)
    if not path.exists() or path.read_text(encoding='utf8') != text:
        path.write_text(text, encoding='utf8', newline='\n')


def h(s):
    v=1469598103934665603
    for c in s.encode(): v=((v^c)*1099511628211)&(2**64-1)
    return 'fgh_%016x'%v
out={}
def add(name,targs,types,ret):
    sig=name+targs+'('+''.join(t+',' for t in types)
    par=', '.join(f'{t} a{i}' for i,t in enumerate(types)); arg=', '.join(f'a{i}' for i in range(len(types)))
    out[h(sig)]=f'FG {ret} {h(sig)}({par}) {{ {"" if ret=="void" else "return "}{name}{targs}({arg}); }}'
C='CpuContext*';U='uint32_t';D='double';P='PpcPairVec'
ok={'uint32_t':U,'int32_t':U,'double':D,'float':'float','PpcPairVec':P,'struct CpuContext*':C,'CpuContext*':C,'uint64_t':'uint64_t','uint16_t':U,'uint8_t':U}
rets=dict(ok,void='void')
forms={}
def declared(name,targs,types,result):
    # generated code can call it by name, the reader converts the arguments to these types
    add(name,targs,types,rets[result]); forms.setdefault(name,set()).add((result,tuple(types)))
skip={'PpcSingleBitsToFloat','PpcFmaddBroadcastInline','PpcMergePairInline','PpcSumPairInline','PpcFusedPairInline','PpcWidenSingleBitsInline','PpcQuietSingleNanBitsInline','PPC_Undefined','PpcPsRsqrteLaneBitsInline'}
for f in sorted(INCLUDE.glob('isa/*.h')) + sorted(INCLUDE.glob('guest_abi/*.h')) + sorted(INCLUDE.glob('memory*.h')):
    t=f.read_text(encoding='utf8')
    for m in re.finditer(r'(template\s*<[^>]*>\s*)?(?:extern "C" )?(?:\[\[\w+\]\] )?((?:MKW_\w+ |inline |static )*)(double|float|uint32_t|uint16_t|void|PpcPairVec|int32_t|uint64_t)\s+((?:PPC_[A-Z]|Ppc[A-Z]|VI_HLE_|DSP_HLE_|WPAD_HLE_|OS_HLE_)\w*)\s*\(([^)]*)\)',t):
        if m[1] or m[4] in skip or 'Psq' in m[4]: continue
        ps=[re.sub(r'\s*\b\w+$','',p.strip().split('=')[0].strip()) if p.strip() else None for p in m[5].split(',')]; ps=[p for p in ps if p and p!='void']
        if any(p not in ok for p in ps): continue
        declared(m[4],'',[ok[p] for p in ps],m[3])
for w in (0,1):
    for i in range(8):
        for s in ('','Stack'): add(f'PPC_PsqStKnown{s}ScalarInline',f'<{w}u, {i}u, 0x00000000u>',[C,U,D],'void')
for w in (0,1):
    for t in (0,4,5,6,7): add('FgPsqL',f'<{w}u, {t}u>',[U,U],D); add('FgPsqSt',f'<{w}u, {t}u>',[U,D,U],'void')
B=('false','true')
for a in B:
    for b in B:
        for c in B: declared('PpcRoundedMaddInline',f'<{a}, {b}, {c}>',[D]*3,'float')
for l in (0,1): declared('PpcSumPairInline',f'<{l}>',[P]*3,P)
for t in ('',*(f'<{b}>' for b in B)): declared('PpcRoundPs0Inline',t,[D],D)
for bits in (8,16,32,64): declared(f'Memory::Read{bits}','',[U],f'uint{bits}_t')
declared('MemoryInline::FlatZero32','',[U],'void'); add('FgPs1Value','',[D],'float'); add('FgUndefined','',[U,U,'uint8_t*'],'void'); declared('OS_HLE_ServicePollLoop','',[U],'void')
add('fgc_landing','',['uint8_t*',C,U],U); add('fgc_mark','',['uint8_t*',C],'void'); add('fgc_markctx','',['uint8_t*',C],'void'); declared('ReportMissingCpuTarget','',[U,C],'void'); declared('PpcCrLogicalResident','',[U]*5,U)
def refs(n,t,k): s=n+t+'refs'; out[h(s)]=f'FG void {h(s)}(uint32_t* p) {{ {n}{t}({", ".join(f"p[{i}]" for i in range(k))}); }}'
refs('PpcSqrtHighWordPrefix','',5); refs('PpcSqrtLowWordPrefix','',7); [refs('MemoryInline::CopyByteLoopPrefix',f'<{x}>',3) for x in (1,-1)]
add('MemoryInline::ProbeStackGuard8','',[U]*3,'int32_t')
for name in ('Memory::ReadFloat32', 'Memory::ReadFloat64'):
    declared(name, '', [U], D)
for name in ('std::sqrt', 'FgPs1ReciprocalInput', 'FgPs1RsqrteInput'):
    add(name, '', [D], D)
add('FgPsqStoreValue', '', [U, D], D)
add('FgPsqStoreValue', '', [U, D, D], D)
# clones without a context pass the gqr as a value
for w in (0, 1):
    add('FgPsqLResolved', f'<{w}u>', [U, U], D)
    add('FgPsqStResolved', f'<{w}u>', [U, U, D], 'void')
    for i in range(8):
        for stack in B:
            add('PPC_PsqLStateInline', f'<{w}u, {i}u, {stack}>', [U, U], D)
            add('PPC_PsqStStateInline', f'<{w}u, {i}u, {stack}>', [U, U, D], 'void')
for subtract in B:
    for negate in B:
        declared('PpcDoubleMaddInline', f'<{subtract}, {negate}>', [D] * 3, D)
# sdk functions with a ready-made typed call, by name. the address is a stand-in that only selects the template
text = ''.join(f.read_text(encoding='utf8') for f in sorted(INCLUDE.glob('guest_abi/*')) if f.is_file())
text = re.sub(r'//[^\n]*', '', text)
syms = set(re.findall(r'GUEST_ADDRESS_OF\("([^"]+)"\)', text)) | set(re.findall(r'GUEST_ADDRESS\(([A-Za-z_][\w:]*)\)', text))
syms |= set(x.strip() for x in re.findall(r'^MKW_KNOWN_\w+\(([^,)]+),', text, re.M))
syms.discard('symbol')  # the macro's own parameter
write('generated/guest_symbols_translated.inc', ''.join(f'GUEST_SYMBOL({s}, 0x{0xE0000000 + i * 16:08X}u)\n' for i, s in enumerate(sorted(syms))))
inc=(INCLUDE/'guest_abi/native_cpu_calls.inc').read_text(encoding='utf8'); nat=sorted(set(re.findall(r'^MKW_KNOWN_\w+\(([^,)]+),',inc,re.M))-{'symbol'}); nf=[]
for s in nat: n='fgn_'+s.replace(':','_'); nf.append(n); out[n]=f'FG void {n}(CpuContext* c) {{ InvokeDirectCpu<GUEST_ADDRESS_OF("{s}")>(c); }}'
# the same natives with plain values, for callers that keep the guest registers in host registers
for symbol, call in re.findall(r'^MKW_KNOWN_PURE_TYPED_NATIVE(?:_R3)?\(([^,)]+),(.*)$', inc, re.M):
    name = 'fgr_' + symbol.replace(':', '_')
    values = [f'a{i}' for i in range(call.count('cpu->gpr['))]
    parameters = ', '.join('uint32_t ' + v for v in values)
    out[name] = f'FG int64_t {name}({parameters}) {{ return FgResident<GUEST_ADDRESS_OF("{symbol}")>({", ".join(values)}); }}'
items = sorted(out.items())
# and the ones written by hand
fixed = []
for source in ('support.cpp', 'dispatch.cpp', 'guards.cpp'):
    text = (Path(__file__).parent / source).read_text(encoding='utf8')
    fixed += re.findall(r'^FG [^(;]*?\b(fgc_\w+)\(', text, re.M)
# fgs_l4 and the like share two helpers, but fastgen checks the name that matches the wrapper
fixed += [f'fgc_{way}{count}' for way in 'ls' for count in (4, 8)]
write('helpers.txt', ''.join(k + '\n' for k in sorted([k for k, _ in items] + fixed)))
for k in range(PARTS):
    write(f'helpers_{k}.cpp', '#include "support.h"\n' + ''.join(v + '\n' for _, v in items[k::PARTS]))
types = dict(double='T_F64', float='T_F32', uint32_t='T_U32', int32_t='T_I32', uint16_t='T_U16', uint8_t='T_U8', void='T_VOID', PpcPairVec='T_PAIR', uint64_t='T_U64')
types[C] = 'T_CTX'
# name, result and arguments. the reader lowers the ones with overloads itself
write('helper_returns.inc', ''.join(
    f'{{"{n}", {{{types[r]}, {{{", ".join(types[a] for a in args)}}}}}}},\n'
    for n, known in sorted(forms.items()) if len(known) == 1 for r, args in known))
