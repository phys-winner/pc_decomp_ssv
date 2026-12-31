"""Execute lifted moving rewind/boost decay and production 120-only adapters."""
import ctypes as C
from pathlib import Path
import subprocess
import tempfile
from fps_hooks import fps_hooks
from test_fps120 import body
from test_fps_regressions import ROOT, CLANG, generated_body


def guest(address, unit, damaged=False):
    source = generated_body(unit, address)
    if damaged:
        # A fresh lift already contains the hooks: take them out again for the 'patch missing' variant.
        source = ''.join(line for line in source.splitlines(True) if 'if (ss_fps_rewind_scale() != 1.0f)' not in line)
        source = source.replace('ss_fps_retention(sse_f32(MEM32(0xBA1C68)))', 'sse_f32(MEM32(0xBA1C68))')
        assert 'ss_fps_' not in source, address
        return source
    header = '#include "functions.h"\r\n'
    out = fps_hooks((header + source.replace('\n', '\r\n')).encode())
    return out.decode().removeprefix(header).replace('\r\n', '\n')


def check_arm_prototypes():
    # Compile call sites *before* host definitions. A definition pasted in
    # front of each test otherwise hides implicit-int return conventions.
    cases = (
        ('0036', '004B2760', 'unsigned', 'ss_fps_counter_step', '0'),
        ('0226', '007C7B40', 'float', 'ss_fps_rewind_scale', ''),
        ('0373', '00AB2630', 'unsigned', 'ss_fps_rewind_limit', '180'),
        ('0281', '008D2420', 'float', 'ss_fps_retention', '0.9f'),
    )
    args = [str(CLANG), '--target=aarch64-linux-android26', '-std=gnu17',
            '-Werror=implicit-function-declaration', '-fsyntax-only', '-x', 'c', '-']
    for unit, owner, result, name, argument in cases:
        preamble = guest(owner, unit).split(f'void sub_{owner}(void)', 1)[0]
        call = f'{result} checked(void) {{ return {name}({argument}); }}\n'
        subprocess.run(args, input=(preamble + call).encode(), check=True, timeout=15)
        bad = subprocess.run(args, input=call.encode(), capture_output=True, timeout=15)
        assert bad.returncode and b'implicit-function-declaration' in bad.stderr and name.encode() in bad.stderr


def build(folder, damaged=False):
    host=(ROOT/'android/host/fps_unlock.c').read_text()
    prefix=(ROOT/'tools/test_fps_regressions.c').read_text().split('/* PRODUCTION */')[0]
    moving=guest('007C7B40','0226',damaged)
    boost=guest('008D2420','0281',damaged)
    boost_decl=boost.split('void sub_008D2420(void)',1)[0]
    boost=next(line for line in boost.splitlines() if '0x008D247C:' in line)
    code=prefix+r'''
static int void_vm_readable(uint32_t p,unsigned n) {return p && p<sizeof memory && n<=sizeof memory-p;}
static float powf(float k,float t) {
 if(t==.5f) return __builtin_sqrtf(k);
 if(t==.25f) return __builtin_sqrtf(__builtin_sqrtf(k));
 return k;
}
typedef union {uint32_t u32[4];uint64_t u64[2];float f32[4];} xmm_t;
static xmm_t _xmm[8];
static float sse_f32(uint32_t n) {float x;memcpy(&x,&n,4);return x;}
static float moved,retention,move_dt[2];
static unsigned move_calls;
#define UINT32_MAX 0xFFFFFFFFu
static void sub_007B13D0(void) {
 float dt=MEMF(MEM32(g_esp+4));
 if(move_calls<2) move_dt[move_calls]=dt;
 ++move_calls;moved+=dt;g_esp+=8;
}
API float motion_step(unsigned i) {return move_calls==2 && i<2 ? move_dt[i] : 0;}
static void tilt_leaf(void) {retention=MEMF(0x88B0);}
static void damping_leaf(void) {retention=MEMF(0x21F8);}
'''+ moving + boost_decl + r'''
API float boost_decay(unsigned on,unsigned quarter) {
 fast_step=on;step_scale=quarter?.25f:.5f;MEMF(0xBA1C68)=.9f;_xmm[0].f32[0]=1;
 for(unsigned i=0;i<(quarter?4:2);++i) {
'''+boost+r'''
 }
 return _xmm[0].f32[0];
}
'''+ '\n'.join(body(host,name) for name in ('ss_fps_rewind_scale','ss_fps_rewind_limit','ss_fps_helicopter_tilt','ss_fps_vertical_damping','ss_fps_retention'))+r'''
API float moving(unsigned epoch,unsigned ticks) {
 fast_epoch=epoch;g_esp=0x1000;g_ecx=0x4000;MEM32(0x4004)=0x5000;
 MEM32(g_esp+4)=0x6000;MEM32(0x600C)=ticks;MEMF(0xC19A20)=1/60.0f;MEMF(0xBA0D54)=-1;
 move_calls=0;moved=0;sub_007C7B40();return -moved;
}
API unsigned cap(unsigned epoch,unsigned stock) {fast_epoch=epoch;return ss_fps_rewind_limit(stock);}
API float tilt(unsigned on,unsigned invalid) {
 fast_step=on;step_scale=.5f;g_ecx=0x4000;MEM32(0x4000)=invalid?0:0xBBC7F4;
 MEM32(0x4004)=0x5000;MEM32(0x51A0)=0x6000;MEMF(0x88B0)=.81f;
 ss_fps_helicopter_tilt(tilt_leaf);return retention;
}
API float damping(unsigned on,unsigned invalid) {
 fast_step=on;step_scale=.5f;g_ecx=0x1580;
 MEM32(0x14E0)=invalid?0:0xC35F44;MEM32(0x14E8)=0xC35F34;
 MEM32(0x1000)=0x1000;MEM32(0x1580)=0x2120;MEMF(0x21F8)=.36f;
 ss_fps_vertical_damping(damping_leaf);return retention;
}
API float damping_restored(void) {return MEMF(0x21F8);}
API float restored(void) {return MEMF(0x88B0);}
'''
    source=folder/('damaged.c' if damaged else 'current.c');source.write_text(code)
    obj,dll=source.with_suffix('.obj'),source.with_suffix('.dll')
    subprocess.run([str(CLANG),'--target=x86_64-pc-windows-msvc','-Werror=implicit-function-declaration','-O2','-fno-builtin','-fno-math-errno','-c',str(source),'-o',str(obj)],check=True,timeout=30)
    subprocess.run([str(CLANG.with_name('ld.lld.exe')),'-flavor','link','/dll','/noentry','/nodefaultlib',str(obj),'/out:'+str(dll)],check=True,timeout=15)
    lib=C.CDLL(str(dll));lib.motion_step.restype=lib.moving.restype=lib.tilt.restype=lib.restored.restype=lib.damping.restype=lib.damping_restored.restype=lib.boost_decay.restype=C.c_float
    return lib


def run():
    from _ctypes import FreeLibrary
    check_arm_prototypes()
    with tempfile.TemporaryDirectory(prefix='fps120-lifted-',dir=ROOT/'build') as temp:
        libs=[]
        try:
            lib=build(Path(temp));libs.append(lib);bad=build(Path(temp),True);libs.append(bad)
            for epoch,hz in ((0,60),(1,120)):
                for ticks in (1,30,31,60,120,315,355):
                    assert abs(lib.moving(epoch,ticks)-ticks/hz)<1e-5
                    assert abs(lib.motion_step(0)+ticks/hz+1/60)<1e-5
                    assert abs(lib.motion_step(1)-1/60)<1e-8
            assert abs(bad.moving(1,120)-1)>.9
            for quarter in (0,1):
                assert abs(lib.boost_decay(1,quarter)-.9)<1e-6
                assert abs(bad.boost_decay(1,quarter)-.9)>.08
            assert abs(lib.boost_decay(0,0)-.81)<1e-6
            for n in (10,180): assert lib.cap(1,n)==2*n and lib.cap(0,n)==n
            assert abs(lib.tilt(1,0)-.9)<1e-6 and abs(lib.restored()-.81)<1e-6
            assert abs(lib.damping(1,0)-.2)<1e-6 and abs(lib.damping_restored()-.36)<1e-6
            for on,invalid in ((0,0),(1,1)):
                assert abs(lib.damping(on,invalid)-.36)<1e-6 and abs(lib.damping_restored()-.36)<1e-6
                assert abs(lib.tilt(on,invalid)-.81)<1e-6 and abs(lib.restored()-.81)<1e-6
        finally:
            for dll in libs: FreeLibrary(dll._handle)
    print('PASS: four ARM64 prototypes and rejected implicit calls, signed moving rewind steps, boost decay, removed patches rejected, 3 second cap, tilt/vertical retention and type guards')


if __name__=='__main__': run()
