/* DAH2 - host audio mixer behind the DirectSound HLE (dah2_dsound.c).
 *
 * Voices are the game's sound buffers and streams; their data stays in guest
 * memory and is read (and Xbox-ADPCM decoded) as it plays. The mixer runs on
 * its own thread -- the helper core on the Vita -- and writes 48 kHz stereo to
 * sceAudioOut (Vita) or SDL (PC). */
#ifndef DAH2_AUDIO_H
#define DAH2_AUDIO_H
#include <stdint.h>

enum { DAH2_FMT_PCM16 = 0, DAH2_FMT_PCM8 = 1, DAH2_FMT_XADPCM = 2 };

void dah2_audio_start(void);

/* Returns a voice id (>= 0) or -1 when the format is not one we play. */
int  dah2_voice_new(int is_stream, uint32_t format_tag, int channels, uint32_t rate,
                    uint32_t bits, uint32_t block_align);
void dah2_voice_free(int id);
void dah2_voice_set_data(int id, const uint8_t *host, uint32_t bytes);
void dah2_voice_play(int id, int loop, int from_start);
void dah2_voice_stop(int id);
void dah2_voice_pause(int id, int paused);
int  dah2_voice_playing(int id);              /* 0 stopped, 1 playing, 3 playing+looping */
void dah2_voice_volume(int id, int32_t hundredths_db);
void dah2_voice_frequency(int id, uint32_t hz);   /* 0: the format's own rate */
void dah2_voice_pitch(int id, int32_t pitch);     /* Xbox units: 48000 * 2^(p/4096) Hz */
void dah2_voice_mix2d(int id, float left, float right);
void dah2_voice_3d(int id, int on);
void dah2_voice_position(int id, float x, float y, float z);
void dah2_voice_distances(int id, float mind, float maxd);
void dah2_voice_rolloff(int id, const float *curve, int n);

/* Play cursor in bytes of the buffer's own data (Bink writes behind it). */
uint32_t dah2_voice_get_cursor(int id);
void     dah2_voice_set_cursor(int id, uint32_t byte_offset);

/* Streams: packets are queued in order; dah2_voice_done() counts the packets
 * the mixer has finished with (monotonic), so the caller completes that many
 * of its oldest. Returns 0 when queued, -1 when the queue is full. */
int      dah2_stream_queue(int id, const uint8_t *host, uint32_t bytes);
uint32_t dah2_voice_done(int id);
void     dah2_stream_flush(int id);

#endif
