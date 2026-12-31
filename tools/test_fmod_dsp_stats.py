"""Exercise DSP telemetry and the menu music timer without a device or wall-clock delays."""
import os
from pathlib import Path
import subprocess
from zlib import crc32
from test_lift32_ops import compiler

ROOT=Path(__file__).resolve().parents[1]


def main():
    out=ROOT/'build/p5e-tests/stats';out.mkdir(parents=True,exist_ok=True)
    cc,env=compiler();exe=out/('stats.exe' if os.name=='nt' else 'stats')
    src=(ROOT/'android/host/ss_fmod_output.c').read_text(encoding='utf-8')
    assert src.count('if (music_profile) music_sample(')==1
    assert 'music_profile = stats && !strcmp(stats, "1");' in src and 'getenv("SS_FMOD_DSP_STATS")' in src
    # The always-on counters between the two have their own state (tools/test_engine_ring.py).
    music=(src[src.index('static uint32_t music_object'):src.index('/* The engine synthesiser')]+
           src[src.index('static void music_sample('):src.index('int ss_fmod_produce(void)')])
    for level in range(1,6):
        key=crc32(f'frontendmenu/music/music_level_{level}'.encode('ascii')) ^ 0xffffffff
        assert f'0x{key:08x}' in music
    script=(ROOT/'tools/build_android.py').read_text(encoding='utf-8')
    assert '0x0086DC10: "ss_audio_bank_cached"' in script
    fixture=(ROOT/'tools/tests/fmod_stats_cases.c').read_text(encoding='utf-8')
    cases=out/'fmod_stats_cases.c'
    cases.write_text(fixture.replace('/* PRODUCTION_MUSIC */',music),encoding='utf-8')
    sources=[cases,ROOT/'android/host/ss_fmod_native_dsp.c']
    flags=['-std=c11','-O2','-DSS_FMOD_DSP_TEST','-ffp-contract=off']
    if 'P2B_LINK' in env:
        objects=[]
        for src in sources:
            obj=out/(src.stem+'.obj')
            subprocess.run(cc+flags+['-c',str(src),'-o',str(obj)],env=env,check=True,capture_output=True,text=True,timeout=60)
            objects.append(str(obj))
        subprocess.run([env['P2B_LINK'],'/nologo',*objects,'/out:'+str(exe),'/subsystem:console','libcmt.lib','libvcruntime.lib','libucrt.lib','kernel32.lib'],env=env,check=True,capture_output=True,text=True,timeout=60)
    else:
        subprocess.run(cc+flags+list(map(str,sources))+['-lm','-o',str(exe)],check=True,timeout=60)
    result=subprocess.run([str(exe)],check=True,capture_output=True,text=True,timeout=10)
    before,rest=result.stderr.split('BEFORE_THRESHOLD\n')
    first,rest=rest.split('AFTER_FIRST\n')
    between,rest=rest.split('BEFORE_SECOND\n')
    second,after=rest.split('AFTER_SECOND\n')
    assert not before and not between and not after,result.stderr
    assert first.count('[ss-fmod-dsp]')==3 and second.count('[ss-fmod-dsp]')==3,result.stderr
    assert 'calls=3 samples=1440 native_calls=1 native_samples=480' in first,result.stderr
    assert 'calls=5 samples=2400 native_calls=1 native_samples=480' in second,result.stderr
    assert 'fn=1006C4AC branch=80000006 calls=1 samples=1024' in first,result.stderr
    logs=result.stdout
    assert logs.count('[music] ms=')==3 and logs.count('[music-project]')==2,logs
    assert 'rms=0.70710' in logs and 'cmd=2/0/1' in logs and 'free=27' in logs
    assert 'ch=10580004 bits=00000001 group=0000b000 paused=1 mute=2 gain=0.04000 priority=55' in logs
    assert 'voice=00000400 event=00000780 id=fadedead gain=0.3700' in logs
    assert 'local_pause=1 channels=1/4 paused=1 mute=0 music=1' in logs and 'channels=0/4294967295' in logs
    assert 'current=55000 peak=110000' in logs and 'entries=1 present=01' in logs
    assert 'bytes=6454176 handle=00000000 stale=1' in logs
    assert 'bytes=6454176 handle=06480001 stale=0' in logs
    print('PASS menu music telemetry and 256 cache cases including stale bank, streaming, reuse and AL')
    print('PASS DSP stats opt-in, cumulative function/branch/sample counts, and exact five-second output cadence')


if __name__=='__main__':
    try:main()
    except subprocess.CalledProcessError as e:
        print(e.stdout or '',e.stderr or '');raise
