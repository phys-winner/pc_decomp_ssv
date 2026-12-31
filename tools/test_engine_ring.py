"""The game's engine ring (3 x 512 frames at 44.1 kHz) must survive every mix the native output asks for.

The block rule and the gap are read from ss_fmod_output.c, the ring is modelled as the lifted code works (8A0C40 writes a
block of 512 when one is free, polled every 5 ms; 86A3C0 gives silence after an underrun until the ring is full again).
The switch "1024" is the sound of 0.3: at 24 kHz it has to starve in this model, else the model proves nothing.
A refill thread that is late (it has no priority over the other game threads) must not make a hole either: engine_wait()
holds the mix back while the queue has more than 100 ms. Without the wait the late thread has to show in the model."""
from pathlib import Path
import re

SOURCE = (Path(__file__).resolve().parents[1] / 'android/host/ss_fmod_output.c').read_text(encoding='utf-8')
RING, PART, READ, ENGINE_RATE, POLL_MS = 3 * 512, 512, 1024, 44100, 5.0     # FMOD reads the engine in whole READs


def rule(switch, rate):
    """producer_block and the gap in ms, as init() sets them."""
    line = re.search(r'producer_block = block && !strcmp\(block, "480"\) \? SS_AUDIO_BLOCK : (.+);', SOURCE).group(1)
    assert line == '!old && mixer_rate < SS_AUDIO_RATE ? 512 : 1024', line
    gap = re.search(r'gap_ms = old \? 0 : producer_block == SS_AUDIO_BLOCK \? 8 : (\d+);', SOURCE).group(1)
    old = switch == '1024'
    return 512 if not old and rate < 48000 else 1024, 0.0 if old else float(gap)


def wait_floor(switch):
    """The part of the queue in ms that engine_wait() leaves alone, 0 when the switch turns the wait off."""
    share = re.search(r'engine_wait_frames = old \? 0 : mixer_rate / (\d+);', SOURCE).group(1)
    return 0.0 if switch == '1024' else 1000 / int(share)


def starved(switch, rate, mix_ms=2.0, seconds=20.0, late_ms=0.0, wait=True):
    """Share of mixes that found the ring empty; the lead of the native queue is 600 ms at 24 kHz, 200 ms at 48 kHz."""
    block, gap = rule(switch, rate)
    need = block * ENGINE_RATE / rate
    lead = 600.0 if rate < 48000 else 200.0
    floor = wait_floor(switch) if wait else 0.0
    level, refilling, now, poll, queued_until, holes, mixes, polls, gave_up, buffered = RING, False, 0.0, 0.0, 0.0, 0, 0, 0, False, 0.0
    while now < seconds * 1000:
        while poll <= now:                       # the guest thread fills what is free, one part per free part
            while level + PART <= RING:
                level += PART
            polls += 1
            poll += late_ms if late_ms and polls % 100 == 0 else POLL_MS
        if refilling and level >= RING:
            refilling = False
        if queued_until - now < lead:
            if floor and (refilling or level < RING) and not gave_up:
                if queued_until - now >= floor:
                    now += 2.0
                    continue
                gave_up = True
            elif level >= RING and not refilling:
                gave_up = False
            mixes += 1
            buffered -= need
            hole = False
            while buffered < 0:
                buffered += READ
                hole |= refilling or level < READ
                if not refilling:
                    level = max(0, level - READ)
                    refilling = level == 0      # 86A3C0: the last part taken, silence until all parts are full
            holes += hole
            queued_until = max(queued_until, now) + block * 1000 / rate
            now += max(mix_ms, gap)
        else:
            now += 1.0
    return holes / mixes


assert 'mix_started = void_monotonic_ns();\n                produced = ss_fmod_produce();' in (
    Path(__file__).resolve().parents[1] / 'android/host/ss_audio_native.c').read_text(encoding='utf-8').replace('\r\n', '\n')
assert starved('1024', 24000) > 0.3
for mix_ms in (1.0, 3.0, 6.0, 12.0):
    for hz in (24000, 48000):
        assert starved(None, hz, mix_ms) == 0, (hz, mix_ms, starved(None, hz, mix_ms))
assert 'if (level >= lead_frames || engine_wait((uint32_t)level)) return 0;' in SOURCE
assert 'return !MEM8(reader + 92) && !MEM32(reader + 0x78);' in SOURCE     # ready = all parts full, as in the model
for hz in (24000, 48000):
    for late_ms in (30.0, 60.0, 90.0):
        assert starved(None, hz, late_ms=late_ms) == 0, (hz, late_ms, starved(None, hz, late_ms=late_ms))
    assert starved(None, hz, late_ms=60.0, wait=False) > 0, hz
    assert starved(None, hz, late_ms=5000.0) > 0        # nobody refills: the sound has to go on without the engine
print(f"PASS engine ring: 0.3 at 24 kHz starves in {starved('1024', 24000):.0%} of the mixes, now in none")
