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
def add(name,targs,types,ret,src=-1,extra=''):
    sig=name+targs+'('+''.join(('src ' if i==src else '')+t+',' for i,t in enumerate(types))+extra
    par=', '.join(f'{t} a{i}' for i,t in enumerate(types)); arg=', '.join(f'PpcPsqStoreSource{{a{i}}}' if i==src else f'a{i}' for i in range(len(types)))
    out[h(sig)]=f'FG {ret} {h(sig)}({par}) {{ {"" if ret=="void" else "return "}{name}{targs}({arg}); }}'
C='CpuContext*';U='uint32_t';D='double';P='PpcPairVec'
ok={'uint32_t':U,'int32_t':U,'double':D,'float':'float','PpcPairVec':P,'struct CpuContext*':C,'CpuContext*':C,'uint64_t':'uint64_t','uint16_t':U,'uint8_t':U}
rets=dict(ok,void='void')
inl='Abs Add Div Fmadd Fmsub Merge Mul Neg Sub Splat'.split(); tab=[]
skip={'PpcSingleBitsToFloat','PpcFmaddBroadcastInline','PpcMergePairInline','PpcSumPairInline','PpcFusedPairInline','PpcWidenSingleBitsInline','PpcQuietSingleNanBitsInline','PPC_Undefined','PpcPsRsqrteLaneBitsInline'}
for f in sorted(INCLUDE.glob('isa/*.h')) + sorted(INCLUDE.glob('guest_abi/*.h')) + sorted(INCLUDE.glob('memory*.h')):
    t=f.read_text(encoding='utf8')
    for m in re.finditer(r'(template\s*<[^>]*>\s*)?(?:extern "C" )?(?:\[\[\w+\]\] )?((?:MKW_\w+ |inline |static )*)(double|float|uint32_t|uint16_t|void|PpcPairVec|int32_t|uint64_t)\s+((?:PPC_[A-Z]|Ppc[A-Z]|VI_HLE_|DSP_HLE_|WPAD_HLE_|OS_HLE_)\w*)\s*\(([^)]*)\)',t):
        if m[1] or m[4] in skip or 'Psq' in m[4]: continue
        ps=[re.sub(r'\s*\b\w+$','',p.strip().split('=')[0].strip()) if p.strip() else None for p in m[5].split(',')]; ps=[p for p in ps if p and p!='void']
        if any(p not in ok for p in ps): continue
        ret=rets[m[3]]; add(m[4],'',[ok[p] for p in ps],ret); tab.append((m[4],m[3]))
for w in (0,1):
    for i in range(8):
        t=f'<{w}u, {i}u>'; add('PPC_PsqLGqrInline',t,[C,U,U],D); add('PPC_PsqLStackInline',t,[C,U],D)
        for s in (-1,1): add('PPC_PsqStGqrInline',t,[C,U,U,D],'void',s if s<0 else 3); add('PPC_PsqStStackInline',t,[C,U,D],'void',s if s<0 else 2)
        t=f'<{w}u, {i}u, 0x00000000u>'
        for s in ('','Stack'): add(f'PPC_PsqLKnown{s}Inline',t,[C,U],D); add(f'PPC_PsqStKnown{s}ScalarInline',t,[C,U,D],'void'); [add(f'PPC_PsqStKnown{s}Inline',t,[C,U,D],'void',x) for x in (-1,2)]
for w in (0,1):
    for t in (0,4,5,6,7): add('FgPsqL',f'<{w}u, {t}u>',[U,U],D); add('FgPsqSt',f'<{w}u, {t}u>',[U,D,U],'void'); add('FgPsqSt',f'<{w}u, {t}u>',[U,D,U],'void',1)
B=('false','true')
for a in B:
    for b in B:
        for c in B: add('PpcRoundedMaddInline',f'<{a}, {b}, {c}>',[D]*3,'float')
for l in (0,1): add('PpcSumPairInline',f'<{l}>',[P]*3,P)
add('PpcRoundPs0Inline','',[D],D); [add('PpcRoundPs0Inline',f'<{b}>',[D],D) for b in B]
for n in ('Read8','Read16','Read32'): add('Memory::'+n,'',[U],U)
add('MemoryInline::FlatZero32','',[U],'void'); add('FgPs1Value','',[D],'float'); add('FgUndefined','',[U,U],'void'); add('OS_HLE_ServicePollLoop','',[U],'void')
add('fgc_landing','',['uint8_t*'],U); add('fgc_mark','',['uint8_t*',C],'void'); add('fgc_markctx','',['uint8_t*',C],'void'); add('ReportMissingCpuTarget','',[U,C],'void'); add('PpcCrLogicalResident','',[U]*5,U)
def refs(n,t,k): s=n+t+'refs'; out[h(s)]=f'FG void {h(s)}(uint32_t* p) {{ {n}{t}({", ".join(f"p[{i}]" for i in range(k))}); }}'
refs('PpcSqrtHighWordPrefix','',5); refs('PpcSqrtLowWordPrefix','',7); [refs('MemoryInline::CopyByteLoopPrefix',f'<{x}>',3) for x in (1,-1)]
for n in ('InvokeIndirectCpu','InvokeIndirectJump'):
    out[h(n+'3')]=f'FG void {h(n+"3")}(uint32_t t, CpuContext* c, IndirectDispatchSite* s) {{ {n}(t, c, s); }}'; out[h(n+'2')]=f'FG void {h(n+"2")}(uint32_t t, CpuContext* c) {{ {n}(t, c); }}'
# sdk functions with a ready-made typed call, by name. the address is a stand-in that only selects the template
text = ''.join(f.read_text(encoding='utf8') for f in sorted(INCLUDE.glob('guest_abi/*')) if f.is_file())
syms = set(re.findall(r'GUEST_ADDRESS_OF\("([^"]+)"\)', text)) | set(re.findall(r'GUEST_ADDRESS\(([A-Za-z_][\w:]*)\)', text))
syms |= set(x.strip() for x in re.findall(r'^MKW_KNOWN_\w+\(([^,)]+),', text, re.M)) - {'symbol'}
write('generated/guest_symbols_translated.inc', ''.join(f'GUEST_SYMBOL({s}, 0x{0xE0000000 + i * 16:08X}u)\n' for i, s in enumerate(sorted(syms))))
inc=(INCLUDE/'guest_abi/native_cpu_calls.inc').read_text(encoding='utf8'); nat=sorted(set(re.findall(r'^MKW_KNOWN_\w+\(([^,)]+),',inc,re.M))-{'symbol'}); nf=[]
for s in nat: n='fgn_'+s.replace(':','_'); nf.append(n); out[n]=f'FG void {n}(CpuContext* c) {{ InvokeDirectCpu<GUEST_ADDRESS_OF("{s}")>(c); }}'
items = sorted(out.items())
write('helpers.txt', ''.join(k + '\n' for k, _ in items))
for k in range(PARTS):
    write(f'helpers_{k}.cpp', '#include "support.h"\n' + ''.join(v + '\n' for _, v in items[k::PARTS]))
types = dict(double='T_F64', float='T_F32', uint32_t='T_U32', int32_t='T_I32', uint16_t='T_U16', void='T_VOID', PpcPairVec='T_PAIR', uint64_t='T_U64')
write('helper_returns.inc', ''.join(f'{{"{n}", {types[t]}}},\n' for n, t in sorted(set(tab))))
