/* Native FMOD/Bink mixer: one 48 kHz stereo or 5.1 PCM16 AAudio stream. */
#ifndef SS_AUDIO_H
#define SS_AUDIO_H
#include <stdint.h>
#include <pthread.h>
#define SS_AUDIO_RATE 48000u
#define SS_AUDIO_BLOCK 480u
extern pthread_mutex_t ss_audio_mutex;
void ss_audio_start(void);
int ss_audio_output_mode(void); /* 0 stereo fold, 1 surround, 2 legacy stereo */
int ss_fmod_produce(void);
int ss_fmod_needs_produce(uint32_t *ahead);
uint64_t ss_fmod_mix_gap_ns(void); /* least time between the starts of two mixes */
struct ss_fmod_faults { uint64_t blocks, short_frames, short_callbacks, engine_mixes, engine_starved, limited, boundary_attacks,
    engine_waits, engine_gave_up; };
void ss_fmod_faults(struct ss_fmod_faults *since_start);
void ss_audio_wake(void);
uint32_t ss_audio_mixer_rate(void);
uint32_t ss_audio_software_channels(uint32_t requested);
void void_machine_audio_priority(void);
void ss_fmod_mix(int32_t *out, uint32_t frames, uint32_t output_channels);
void ss_bink_mix(int32_t *out, uint32_t frames);
void ss_fmod_description(void);
void ss_bink_open_sound(void);
int ss_audio_entry(uint32_t va);
#endif
