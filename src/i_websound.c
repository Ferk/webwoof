//
// WebAssembly sound stubs.
//

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <emscripten/emscripten.h>
#include <SDL3/SDL.h>

#include "doomstat.h"
#include "doomtype.h"
#include "i_oalequalizer.h"
#include "i_oalsound.h"
#include "i_oalstream.h"
#include "i_printf.h"
#include "i_sound.h"
#include "m_array.h"
#include "m_config.h"
#include "m_fixed.h"
#include "memio.h"
#include "mus2mid.h"
#include "p_mobj.h"
#include "r_main.h"
#include "sounds.h"
#include "tables.h"
#include "w_wad.h"
#include "z_zone.h"

#define TSF_IMPLEMENTATION
#define TSF_STATIC
#include "tsf.h"
#define TML_IMPLEMENTATION
#define TML_STATIC
#include "tml.h"

#define DMXHDRSIZE 8
#define DMXPADSIZE 16
#define WEB_AUDIO_CHANNELS 2
#define WEB_MIX_CHUNK_FRAMES 1024
#define VOL_TO_GAIN(x) ((float)(x) / 127.0f)

boolean oal_use_doppler;
boolean auto_gain;

static boolean force_flip_pan;
static boolean snd_hrtf;
static int snd_resampler;
static int snd_absorption;
static int snd_doppler;
static int opl_gain;
static int num_opl_chips;
static boolean opl_stereo_correct;
static int midi_complevel;
static int midi_reset_type;
static int midi_reset_delay;
static boolean midi_ctf;
static boolean midi_sysex_volume;
static int midi_gain;

static int snd_equalizer, default_equalizer;
static int snd_eq_preamp, default_preamp;
static int snd_eq_low_gain, default_low_gain;
static int snd_eq_low_cutoff, default_low_cutoff;
static int snd_eq_mid1_gain, default_mid1_gain;
static int snd_eq_mid1_center, default_mid1_center;
static int snd_eq_mid1_width, default_mid1_width;
static int snd_eq_mid2_gain, default_mid2_gain;
static int snd_eq_mid2_center, default_mid2_center;
static int snd_eq_mid2_width, default_mid2_width;
static int snd_eq_high_gain, default_high_gain;
static int snd_eq_high_cutoff, default_high_cutoff;

enum
{
    COMP_VANILLA,
    COMP_STANDARD,
    COMP_FULL,
    COMP_NUM,
};

enum
{
    RESET_TYPE_NO_SYSEX,
    RESET_TYPE_GM,
    RESET_TYPE_GS,
    RESET_TYPE_XG,
    RESET_NUM,
};

#define WEB_OPL_MAX_CHIPS 6

static const char *resampler_strings[] = {"Browser", NULL};

typedef struct
{
    Uint8 *data;
    int length;
    int samplerate;
} web_sfx_t;

typedef struct
{
    const web_sfx_t *sfx;
    double pos;
    float pitch;
    float volume_gain;
    float limiter_gain;
    int separation;
    Uint64 start_ticks;
    Uint64 duration_ticks;
    boolean looping;
    boolean playing;
    boolean paused;
} web_channel_t;

static SDL_AudioStream *web_audio;
static web_sfx_t *web_sfx;
static int web_sfx_count;
static web_channel_t web_channels[MAX_CHANNELS];
static float web_listener_gain = 1.0f;
static boolean web_audio_enabled;

typedef struct
{
    tml_message *messages;
    const char *format;
} web_song_t;

static tsf *web_tsf;
static web_song_t *web_music_song;
static tml_message *web_music_message;
static double web_music_time_ms;
static float web_music_volume = 1.0f;
static boolean web_music_playing;
static boolean web_music_paused;
static boolean web_music_looping;
static const char *web_music_format = "";

static const char *soundfont_paths[] =
{
    "/libsdl/woof/soundfont.sf2",
    "/soundfont.sf2",
    "soundfont.sf2",
};

static void WebMusic_Lock(void)
{
    if (web_audio)
    {
        SDL_LockAudioStream(web_audio);
    }
}

static void WebMusic_Unlock(void)
{
    if (web_audio)
    {
        SDL_UnlockAudioStream(web_audio);
    }
}

static void WebMusic_ResetSong(void)
{
    if (web_tsf)
    {
        tsf_reset(web_tsf);
    }

    web_music_message = web_music_song ? web_music_song->messages : NULL;
    web_music_time_ms = 0.0;
}

static void WebMusic_ProcessMessage(const tml_message *message)
{
    switch (message->type)
    {
        case TML_PROGRAM_CHANGE:
            tsf_channel_set_presetnumber(web_tsf, message->channel,
                                         message->program,
                                         message->channel == 9);
            break;

        case TML_NOTE_ON:
            if (message->velocity)
            {
                tsf_channel_note_on(web_tsf, message->channel, message->key,
                                    (float)message->velocity / 127.0f);
            }
            else
            {
                tsf_channel_note_off(web_tsf, message->channel, message->key);
            }
            break;

        case TML_NOTE_OFF:
            tsf_channel_note_off(web_tsf, message->channel, message->key);
            break;

        case TML_PITCH_BEND:
            tsf_channel_set_pitchwheel(web_tsf, message->channel,
                                       message->pitch_bend);
            break;

        case TML_CONTROL_CHANGE:
            tsf_channel_midi_control(web_tsf, message->channel,
                                     message->control,
                                     message->control_value);
            break;
    }
}

static void WebMusic_Render(float *mix, int frames)
{
    float music[WEB_MIX_CHUNK_FRAMES * WEB_AUDIO_CHANNELS];
    int offset = 0;

    if (!web_tsf || !web_music_song || !web_music_playing
        || web_music_paused)
    {
        return;
    }

    while (offset < frames)
    {
        while (web_music_message
               && web_music_message->time <= web_music_time_ms + 0.001)
        {
            WebMusic_ProcessMessage(web_music_message);
            web_music_message = web_music_message->next;
        }

        if (!web_music_message)
        {
            if (web_music_looping)
            {
                WebMusic_ResetSong();
                continue;
            }

            web_music_playing = false;
            tsf_note_off_all(web_tsf);
            break;
        }

        double next_frames =
            ((double)web_music_message->time - web_music_time_ms)
            * (double)SND_SAMPLERATE / 1000.0;
        int chunk = (int)ceil(next_frames);

        if (chunk < 1)
        {
            chunk = 1;
        }
        if (chunk > frames - offset)
        {
            chunk = frames - offset;
        }

        tsf_render_float(web_tsf, music, chunk, 0);

        for (int i = 0; i < chunk * WEB_AUDIO_CHANNELS; ++i)
        {
            mix[offset * WEB_AUDIO_CHANNELS + i] += music[i]
                                                 * web_music_volume;
        }

        web_music_time_ms += (double)chunk * 1000.0
                           / (double)SND_SAMPLERATE;
        offset += chunk;
    }
}

static void FadeInOutMono8(byte *data, int size, int freq)
{
    const int fadelen = freq / 100;

    if (size <= 0 || fadelen <= 0)
    {
        return;
    }

    if (data[0] != 128)
    {
        for (int i = 0; i < fadelen && i < size; ++i)
        {
            data[i] = (data[i] - 128) * i / fadelen + 128;
        }
    }

    if (data[size - 1] != 128)
    {
        for (int i = 0; i < fadelen && i < size; ++i)
        {
            data[size - 1 - i] = (data[size - 1 - i] - 128) * i / fadelen + 128;
        }
    }
}

static void WebMixAudio(void *userdata, SDL_AudioStream *stream,
                        int additional_amount, int total_amount)
{
    (void)userdata;
    (void)total_amount;

    int frames = additional_amount / (int)(sizeof(float) * WEB_AUDIO_CHANNELS);
    float mix[WEB_MIX_CHUNK_FRAMES * WEB_AUDIO_CHANNELS];

    while (frames > 0)
    {
        const int chunk = frames > WEB_MIX_CHUNK_FRAMES ? WEB_MIX_CHUNK_FRAMES
                                                        : frames;

        memset(mix, 0, (size_t)chunk * WEB_AUDIO_CHANNELS * sizeof(*mix));

        if (web_audio_enabled)
        {
            for (int channel = 0; channel < MAX_CHANNELS; ++channel)
            {
                web_channel_t *ch = &web_channels[channel];

                if (!ch->playing || ch->paused || !ch->sfx)
                {
                    continue;
                }

                float left = 1.0f;
                float right = 1.0f;
                if (ch->separation < NORM_SEP)
                {
                    right = (float)ch->separation / (float)NORM_SEP;
                }
                else if (ch->separation > NORM_SEP)
                {
                    left = (float)(255 - ch->separation) / (float)(255 - NORM_SEP);
                }

                left = fmaxf(0.0f, fminf(left, 1.0f));
                right = fmaxf(0.0f, fminf(right, 1.0f));

                const double step = (double)ch->sfx->samplerate
                                  / (double)SND_SAMPLERATE * ch->pitch;
                const float gain = ch->volume_gain * ch->limiter_gain
                                 * web_listener_gain;

                for (int i = 0; i < chunk; ++i)
                {
                    int sample_index = (int)ch->pos;

                    if (sample_index >= ch->sfx->length)
                    {
                        if (ch->looping && ch->sfx->length > 0)
                        {
                            ch->pos = fmod(ch->pos, (double)ch->sfx->length);
                            sample_index = (int)ch->pos;
                        }
                        else
                        {
                            ch->playing = false;
                            break;
                        }
                    }

                    const int next_index =
                        sample_index + 1 < ch->sfx->length ? sample_index + 1
                                                           : sample_index;
                    const float frac = (float)(ch->pos - (double)sample_index);
                    const float a =
                        ((float)ch->sfx->data[sample_index] - 128.0f) / 128.0f;
                    const float b =
                        ((float)ch->sfx->data[next_index] - 128.0f) / 128.0f;
                    const float sample = a + (b - a) * frac;

                    mix[i * 2] += sample * gain * left;
                    mix[i * 2 + 1] += sample * gain * right;

                    ch->pos += step;
                }
            }

            WebMusic_Render(mix, chunk);
        }

        for (int i = 0; i < chunk * WEB_AUDIO_CHANNELS; ++i)
        {
            mix[i] = fmaxf(-1.0f, fminf(mix[i], 1.0f));
        }

        SDL_PutAudioStreamData(stream, mix,
            chunk * WEB_AUDIO_CHANNELS * (int)sizeof(*mix));

        frames -= chunk;
    }
}

EMSCRIPTEN_KEEPALIVE void I_WebEnableAudio(void)
{
    WebMusic_Lock();
    web_audio_enabled = true;
    WebMusic_Unlock();
}

static boolean WebSound_InitSound(void)
{
    SDL_AudioSpec spec = {
        .format = SDL_AUDIO_F32,
        .channels = WEB_AUDIO_CHANNELS,
        .freq = SND_SAMPLERATE,
    };

    if (!SDL_InitSubSystem(SDL_INIT_AUDIO))
    {
        I_Printf(VB_ERROR, "WebSound_InitSound: SDL audio init failed: %s",
                 SDL_GetError());
        return false;
    }

    web_audio = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK,
                                          &spec, WebMixAudio, NULL);
    if (!web_audio)
    {
        I_Printf(VB_ERROR, "WebSound_InitSound: open audio failed: %s",
                 SDL_GetError());
        return false;
    }

    if (!SDL_ResumeAudioStreamDevice(web_audio))
    {
        I_Printf(VB_WARNING, "WebSound_InitSound: resume audio failed: %s",
                 SDL_GetError());
    }

    return true;
}

static boolean WebSound_ReinitSound(void)
{
    return true;
}

static boolean WebSound_AllowReinitSound(void)
{
    return true;
}

static boolean WebSound_CacheSound(struct sfxinfo_s *sfx)
{
    int lumpnum = I_GetSfxLumpNum(sfx);

    if (lumpnum < 0)
    {
        return false;
    }

    while (!sfx->cached)
    {
        byte *lumpdata = W_CacheLumpNum(lumpnum, PU_STATIC);
        const int lumplen = W_LumpLength(lumpnum);

        if (lumplen <= DMXHDRSIZE || lumpdata[0] != 0x03 || lumpdata[1] != 0x00)
        {
            I_Printf(VB_WARNING, "WebSound_CacheSound: unsupported sfx lump");
            Z_Free(lumpdata);
            break;
        }

        const int freq = (lumpdata[3] << 8) | lumpdata[2];
        int size = (lumpdata[7] << 24) | (lumpdata[6] << 16)
                 | (lumpdata[5] << 8) | lumpdata[4];

        if (freq <= 0 || size > lumplen - DMXHDRSIZE
            || size <= DMXPADSIZE * 2)
        {
            Z_Free(lumpdata);
            break;
        }

        byte *sampledata = lumpdata + DMXHDRSIZE + DMXPADSIZE;
        size -= DMXPADSIZE * 2;

        byte *copy = malloc(size);
        if (!copy)
        {
            Z_Free(lumpdata);
            break;
        }

        memcpy(copy, sampledata, size);
        if (!sfx->looping)
        {
            FadeInOutMono8(copy, size, freq);
        }

        web_sfx_t *new_sfx = realloc(web_sfx,
            (web_sfx_count + 1) * sizeof(*web_sfx));
        if (!new_sfx)
        {
            free(copy);
            Z_Free(lumpdata);
            break;
        }

        web_sfx = new_sfx;
        web_sfx[web_sfx_count].data = copy;
        web_sfx[web_sfx_count].length = size;
        web_sfx[web_sfx_count].samplerate = freq;

        sfx->buffer = ++web_sfx_count;
        sfx->cached = true;
        sfx->length = (float)size / (float)freq;

        Z_Free(lumpdata);
    }

    if (!sfx->cached)
    {
        sfx->lumpnum = -2;
        return false;
    }

    return true;
}

static void UpdatePriority(sfxparams_t *params)
{
    params->priority += (127 - params->volume);

    if (params->priority > 255)
    {
        params->priority = 255;
    }
}

static boolean WebSound_AdjustSoundParams(const struct mobj_s *listener,
                                          const struct mobj_s *source,
                                          struct sfxparams_s *params)
{
    int adx, ady, dist;
    angle_t angle;

    params->volume = snd_SfxVolume * params->volume_scale / 15;

    if (params->volume < 1)
    {
        return false;
    }
    else if (params->volume > 127)
    {
        params->volume = 127;
    }

    params->separation = NORM_SEP;

    if (!source || source == players[displayplayer].mo)
    {
        return true;
    }

    if (!listener)
    {
        return true;
    }

    adx = abs((listener->x >> FRACBITS) - (source->x >> FRACBITS));
    ady = abs((listener->y >> FRACBITS) - (source->y >> FRACBITS));

    if (ady > adx)
    {
        const int temp = adx;
        adx = ady;
        ady = temp;
    }

    if (adx)
    {
        const int slope = FixedDiv(ady, adx) >> DBITS;
        const int angle = tantoangle[slope] >> ANGLETOFINESHIFT;
        dist = FixedDiv(adx, finecosine[angle]);
    }
    else
    {
        dist = 0;
    }

    if (!dist)
    {
        return true;
    }
    else if (dist >= params->stop_dist)
    {
        return false;
    }
    else if (dist >= params->clipping_dist)
    {
        params->volume = 0;
        UpdatePriority(params);
        return true;
    }

    if (source->x != players[displayplayer].mo->x
        || source->y != players[displayplayer].mo->y)
    {
        angle = R_PointToAngle2(listener->x, listener->y, source->x, source->y);

        if (angle <= listener->angle)
        {
            angle += 0xffffffff;
        }
        angle -= listener->angle;
        angle >>= ANGLETOFINESHIFT;

        params->separation -= FixedMul(S_STEREO_SWING, finesine[angle]);
    }

    if (dist > params->close_dist)
    {
        params->volume = params->volume * (params->clipping_dist - dist)
                         / (params->clipping_dist - params->close_dist);
    }

    UpdatePriority(params);
    return (params->volume > 0);
}

static void WebSound_UpdateSoundParams(int channel,
                                       const struct sfxparams_s *params)
{
    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return;
    }

    SDL_LockAudioStream(web_audio);

    int separation = params->separation;
    if (force_flip_pan)
    {
        separation = 254 - separation;
    }

    web_channels[channel].volume_gain = VOL_TO_GAIN(params->volume);
    web_channels[channel].separation = separation;

    SDL_UnlockAudioStream(web_audio);
}

static void NoSound_UpdateListenerParams(const struct mobj_s *listener)
{
    (void)listener;
}

static void WebSound_SetGain(int channel, float gain)
{
    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return;
    }

    SDL_LockAudioStream(web_audio);
    web_channels[channel].limiter_gain = gain;
    SDL_UnlockAudioStream(web_audio);
}

static float WebSound_GetOffset(int channel)
{
    float result = 0.0f;

    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return 0.0f;
    }

    SDL_LockAudioStream(web_audio);
    if (web_channels[channel].sfx && web_channels[channel].sfx->samplerate > 0)
    {
        result = (float)(web_channels[channel].pos
                         / web_channels[channel].sfx->samplerate);
    }
    SDL_UnlockAudioStream(web_audio);

    return result;
}

static boolean WebSound_StartSound(int channel, struct sfxinfo_s *sfx,
                                   const struct sfxparams_s *params)
{
    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS
        || sfx->buffer == 0 || sfx->buffer > (unsigned int)web_sfx_count)
    {
        return false;
    }

    SDL_LockAudioStream(web_audio);

    web_channel_t *ch = &web_channels[channel];
    memset(ch, 0, sizeof(*ch));
    ch->sfx = &web_sfx[sfx->buffer - 1];
    ch->pos = params->offset * ch->sfx->samplerate;
    ch->pitch = params->pitch > 0.0f ? params->pitch : 1.0f;
    ch->volume_gain = VOL_TO_GAIN(params->volume);
    ch->limiter_gain = 1.0f;
    ch->separation = params->separation;
    ch->start_ticks = SDL_GetTicks();
    const int remaining = ch->sfx->length > (int)ch->pos
                        ? ch->sfx->length - (int)ch->pos
                        : 0;
    ch->duration_ticks = ch->sfx->samplerate > 0 && params->pitch > 0.0f
                       ? (Uint64)((double)remaining * 1000.0
                                  / ((double)ch->sfx->samplerate
                                     * (double)params->pitch))
                       : 0;
    ch->looping = sfx->looping;
    ch->playing = true;

    SDL_UnlockAudioStream(web_audio);

    SDL_ResumeAudioStreamDevice(web_audio);

    return true;
}

static void WebSound_StopSound(int channel)
{
    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return;
    }

    SDL_LockAudioStream(web_audio);
    web_channels[channel].playing = false;
    SDL_UnlockAudioStream(web_audio);
}

static void WebSound_PauseSound(int channel)
{
    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return;
    }

    SDL_LockAudioStream(web_audio);
    web_channels[channel].paused = true;
    SDL_UnlockAudioStream(web_audio);
}

static void WebSound_ResumeSound(int channel)
{
    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return;
    }

    SDL_LockAudioStream(web_audio);
    web_channels[channel].paused = false;
    SDL_UnlockAudioStream(web_audio);
}

static void WebSound_MuteSound(void)
{
    web_listener_gain = 0.0f;
}

static void WebSound_UnmuteSound(void)
{
    web_listener_gain = 1.0f;
}

static boolean WebSound_SoundIsPlaying(int channel)
{
    boolean result = false;

    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return false;
    }

    SDL_LockAudioStream(web_audio);
    if (web_channels[channel].playing && !web_channels[channel].looping
        && web_channels[channel].duration_ticks > 0
        && SDL_GetTicks() - web_channels[channel].start_ticks
            > web_channels[channel].duration_ticks + 100)
    {
        web_channels[channel].playing = false;
    }
    result = web_channels[channel].playing;
    SDL_UnlockAudioStream(web_audio);

    return result;
}

static boolean WebSound_SoundIsPaused(int channel)
{
    boolean result = false;

    if (!web_audio || channel < 0 || channel >= MAX_CHANNELS)
    {
        return false;
    }

    SDL_LockAudioStream(web_audio);
    result = web_channels[channel].paused;
    SDL_UnlockAudioStream(web_audio);

    return result;
}

static void WebSound_ShutdownSound(void)
{
    if (web_audio)
    {
        SDL_DestroyAudioStream(web_audio);
        web_audio = NULL;
    }

    for (int i = 0; i < web_sfx_count; ++i)
    {
        free(web_sfx[i].data);
    }

    free(web_sfx);
    web_sfx = NULL;
    web_sfx_count = 0;
    memset(web_channels, 0, sizeof(web_channels));
}

static void NoSound_Noop(void)
{
}

static boolean WebMusic_LoadSoundFont(void)
{
    if (web_tsf)
    {
        return true;
    }

    for (int i = 0; i < arrlen(soundfont_paths); ++i)
    {
        FILE *file = fopen(soundfont_paths[i], "rb");

        if (!file)
        {
            continue;
        }

        fclose(file);

        web_tsf = tsf_load_filename(soundfont_paths[i]);
        if (web_tsf)
        {
            tsf_set_output(web_tsf, TSF_STEREO_INTERLEAVED,
                           SND_SAMPLERATE, 0.0f);
            I_Printf(VB_INFO, "TinySoundFont: Loaded %s", soundfont_paths[i]);
            return true;
        }
    }

    I_Printf(VB_WARNING,
             "TinySoundFont: No soundfont.sf2 found; MIDI music disabled.");
    return false;
}

static boolean WebMusic_InitMusic(int device)
{
    (void)device;
    return WebMusic_LoadSoundFont();
}

static void WebMusic_ShutdownMusic(void)
{
    WebMusic_Lock();
    web_music_playing = false;
    web_music_song = NULL;
    web_music_message = NULL;
    if (web_tsf)
    {
        tsf_close(web_tsf);
        web_tsf = NULL;
    }
    WebMusic_Unlock();
}

static void WebMusic_SetMusicVolume(int volume)
{
    WebMusic_Lock();
    web_music_volume = (float)volume / 15.0f;
    WebMusic_Unlock();
}

static void WebMusic_PauseSong(void *handle)
{
    (void)handle;
    WebMusic_Lock();
    web_music_paused = true;
    WebMusic_Unlock();
}

static void WebMusic_ResumeSong(void *handle)
{
    (void)handle;
    WebMusic_Lock();
    web_music_paused = false;
    WebMusic_Unlock();
}

static void *WebMusic_RegisterSong(void *data, int size)
{
    tml_message *messages = NULL;
    const char *format = NULL;

    if (!web_tsf || (!IsMid(data, size) && !IsMus(data, size)))
    {
        return NULL;
    }

    if (IsMid(data, size))
    {
        messages = tml_load_memory(data, size);
        format = "MIDI (TinySoundFont)";
    }
    else
    {
        MEMFILE *instream = mem_fopen_read(data, size);
        MEMFILE *outstream = mem_fopen_write();
        void *outbuf;
        size_t outbuf_len;

        if (mus2mid(instream, outstream) == 0)
        {
            mem_get_buf(outstream, &outbuf, &outbuf_len);
            messages = tml_load_memory(outbuf, outbuf_len);
        }

        mem_fclose(instream);
        mem_fclose(outstream);
        format = "MUS (TinySoundFont)";
    }

    if (!messages)
    {
        I_Printf(VB_ERROR, "TinySoundFont: Failed to load song.");
        return NULL;
    }

    web_song_t *song = malloc(sizeof(*song));
    if (!song)
    {
        tml_free(messages);
        return NULL;
    }

    song->messages = messages;
    song->format = format;

    return song;
}

static void WebMusic_PlaySong(void *handle, boolean looping)
{
    if (!handle || !web_tsf)
    {
        return;
    }

    WebMusic_Lock();
    web_music_song = handle;
    web_music_looping = looping;
    web_music_paused = false;
    web_music_playing = true;
    web_music_format = web_music_song->format;
    WebMusic_ResetSong();
    WebMusic_Unlock();
}

static void WebMusic_StopSong(void *handle)
{
    (void)handle;

    WebMusic_Lock();
    web_music_playing = false;
    web_music_song = NULL;
    web_music_message = NULL;
    if (web_tsf)
    {
        tsf_note_off_all(web_tsf);
    }
    WebMusic_Unlock();
}

static void WebMusic_UnRegisterSong(void *handle)
{
    web_song_t *song = handle;

    if (!song)
    {
        return;
    }

    WebMusic_Lock();
    if (web_music_song == song)
    {
        web_music_playing = false;
        web_music_song = NULL;
        web_music_message = NULL;
    }
    WebMusic_Unlock();

    tml_free(song->messages);
    free(song);
}

static const char **WebMusic_DeviceList(void)
{
    static const char **devices = NULL;

    if (!array_size(devices))
    {
        array_push(devices, "Browser: TinySoundFont");
    }

    return devices;
}

static midiplayertype_t WebMusic_MidiPlayerType(void)
{
    return midiplayer_fluidsynth;
}

static const char *WebMusic_MusicFormat(void)
{
    return web_music_format;
}

static void WebMbf_BindVariables(void)
{
    BIND_BOOL(force_flip_pan, false, "Force reversal of stereo audio channels");
}

static void WebOal_BindVariables(void)
{
    BIND_BOOL_GENERAL(snd_hrtf, false, "[OpenAL 3D] Headphones mode");
    BIND_NUM_SFX(snd_resampler, 1, 0, UL,
        "Sound resampler (0 = Nearest; 1 = Linear; ...)");
    BIND_NUM(snd_absorption, 0, 0, 10,
        "[OpenAL 3D] Air absorption effect (0 = Off; 10 = Max)");
    BIND_NUM_SFX(snd_doppler, 0, 0, 10,
        "[OpenAL 3D] Doppler effect (0 = Off; 10 = Max)");
}

#define WEB_SOUND_MODULE(bind_variables) \
{ \
    WebSound_InitSound, \
    WebSound_ReinitSound, \
    WebSound_AllowReinitSound, \
    WebSound_CacheSound, \
    WebSound_AdjustSoundParams, \
    WebSound_UpdateSoundParams, \
    NoSound_UpdateListenerParams, \
    WebSound_SetGain, \
    WebSound_GetOffset, \
    WebSound_StartSound, \
    WebSound_StopSound, \
    WebSound_PauseSound, \
    WebSound_ResumeSound, \
    WebSound_MuteSound, \
    WebSound_UnmuteSound, \
    WebSound_SoundIsPlaying, \
    WebSound_SoundIsPaused, \
    WebSound_ShutdownSound, \
    NoSound_Noop, \
    NoSound_Noop, \
    NoSound_Noop, \
    bind_variables, \
}

const sound_module_t sound_mbf_module = WEB_SOUND_MODULE(WebMbf_BindVariables);
const sound_module_t sound_3d_module = WEB_SOUND_MODULE(WebOal_BindVariables);

#undef WEB_SOUND_MODULE

static boolean NoMusic_InitMusic(int device)
{
    (void)device;
    return true;
}

static void NoMusic_SetMusicVolume(int volume)
{
    (void)volume;
}

static void NoMusic_Song(void *handle)
{
    (void)handle;
}

static void *NoMusic_RegisterSong(void *data, int size)
{
    (void)data;
    (void)size;
    return NULL;
}

static void NoMusic_PlaySong(void *handle, boolean looping)
{
    (void)handle;
    (void)looping;
}

static const char **NoMusic_DeviceList(void)
{
    static const char **devices = NULL;

    if (!array_size(devices))
    {
        array_push(devices, "Browser: sound effects only");
    }

    return devices;
}

static midiplayertype_t NoMusic_MidiPlayerType(void)
{
    return midiplayer_none;
}

static const char *NoMusic_MusicFormat(void)
{
    return "";
}

static void NoMusic_BindVariables(void)
{
    BIND_BOOL_MUSIC(auto_gain, true, "Auto Gain");
    BIND_NUM_MUSIC(opl_gain, 0, -20, 20, "[OPL3 Emulation] Gain [dB]");
    BIND_NUM_MUSIC(num_opl_chips, 1, 1, WEB_OPL_MAX_CHIPS,
        "[OPL3 Emulation] Number of chips to emulate");
    BIND_BOOL_MUSIC(opl_stereo_correct, false,
        "[OPL3 Emulation] Use MIDI-correct stereo channel polarity");
}

static void NoNativeMidi_BindVariables(void)
{
    BIND_NUM(midi_complevel, COMP_STANDARD, 0, COMP_NUM - 1,
        "[Native MIDI] Compatibility level (0 = Vanilla; 1 = Standard; 2 = Full)");
    BIND_NUM(midi_reset_type, RESET_TYPE_GM, 0, RESET_NUM - 1,
        "[Native MIDI] Reset type (0 = No SysEx; 1 = GM; 2 = GS; 3 = XG)");
    BIND_NUM(midi_reset_delay, -1, -1, 2000,
        "[Native MIDI] Delay after reset (-1 = Auto; 0 = None; 1-2000 = Milliseconds)");
    BIND_BOOL(midi_ctf, true,
        "[Native MIDI] Fix invalid instruments by emulating SC-55 capital tone fallback");
    BIND_BOOL(midi_sysex_volume, false,
        "[Native MIDI] Use SysEx messages to control volume");
    BIND_NUM(midi_gain, 0, -20, 0, "[Native MIDI] Gain [dB]");
}

music_module_t music_oal_module =
{
    NoMusic_InitMusic,
    NoSound_Noop,
    NoMusic_SetMusicVolume,
    NoMusic_Song,
    NoMusic_Song,
    NoMusic_RegisterSong,
    NoMusic_PlaySong,
    NoMusic_Song,
    NoMusic_Song,
    NoMusic_DeviceList,
    NoMusic_BindVariables,
    NoMusic_MidiPlayerType,
    NoMusic_MusicFormat,
};

music_module_t music_mid_module =
{
    WebMusic_InitMusic,
    WebMusic_ShutdownMusic,
    WebMusic_SetMusicVolume,
    WebMusic_PauseSong,
    WebMusic_ResumeSong,
    WebMusic_RegisterSong,
    WebMusic_PlaySong,
    WebMusic_StopSong,
    WebMusic_UnRegisterSong,
    WebMusic_DeviceList,
    NoNativeMidi_BindVariables,
    WebMusic_MidiPlayerType,
    WebMusic_MusicFormat,
};

void I_OAL_DeferUpdates(void) {}
void I_OAL_ProcessUpdates(void) {}
void I_OAL_ShutdownSound(void) {}
void I_OAL_ShutdownModule(void) {}
void I_OAL_SetResampler(void) {}
void I_OAL_ResetSource2D(int channel) { (void)channel; }
void I_OAL_ResetSource3D(int channel, boolean point_source,
                         const struct sfxparams_s *params)
{
    (void)channel;
    (void)point_source;
    (void)params;
}
void I_OAL_UpdateSourceParams(int channel, const ALfloat *position,
                              const ALfloat *velocity)
{
    (void)channel;
    (void)position;
    (void)velocity;
}
void I_OAL_UpdateListenerParams(const ALfloat *position, const ALfloat *velocity,
                                const ALfloat *orientation)
{
    (void)position;
    (void)velocity;
    (void)orientation;
}
const char **I_OAL_GetResamplerStrings(void) { return resampler_strings; }
boolean I_OAL_InitSound(int snd_module) { (void)snd_module; return false; }
boolean I_OAL_ReinitSound(int snd_module) { (void)snd_module; return false; }
boolean I_OAL_AllowReinitSound(void) { return false; }
boolean I_OAL_CacheSound(struct sfxinfo_s *sfx) { (void)sfx; return false; }
float I_OAL_GetOffset(int channel) { (void)channel; return 0.0f; }
boolean I_OAL_StartSound(int channel, struct sfxinfo_s *sfx,
                         const struct sfxparams_s *params)
{
    (void)channel;
    (void)sfx;
    (void)params;
    return false;
}
void I_OAL_StopSound(int channel) { (void)channel; }
void I_OAL_PauseSound(int channel) { (void)channel; }
void I_OAL_ResumeSound(int channel) { (void)channel; }
void I_OAL_MuteSound(void) {}
void I_OAL_UnmuteSound(void) {}
boolean I_OAL_SoundIsPlaying(int channel) { (void)channel; return false; }
boolean I_OAL_SoundIsPaused(int channel) { (void)channel; return false; }
void I_OAL_SetGain(int channel, float gain) { (void)channel; (void)gain; }
void I_OAL_SetVolume(int channel, int volume) { (void)channel; (void)volume; }
void I_OAL_SetPan(int channel, int separation)
{
    (void)channel;
    (void)separation;
}
void I_OAL_BindSoundVariables(void)
{
    WebOal_BindVariables();
}

boolean I_OAL_InitStream(void) { return false; }
void I_OAL_ShutdownStream(void) {}

boolean I_OAL_EqualizerInitialized(void) { return false; }
boolean I_OAL_CustomEqualizer(void) { return false; }
void I_OAL_ShutdownEqualizer(void) {}
void I_OAL_InitEqualizer(void) {}
void I_OAL_SetEqualizer(void) {}
void I_OAL_EqualizerPreset(void) {}
void I_BindEqualizerVariables(void)
{
    M_BindNum("snd_equalizer", &default_equalizer, &snd_equalizer, 0, 0, 4,
              ss_eq, wad_no,
              "Equalizer preset (0 = Off; 1 = Classical; 2 = Rock; "
              "3 = Vocal; 4 = Custom)");
    M_BindNum("snd_eq_preamp", &default_preamp, &snd_eq_preamp, 0, -24, 0,
              ss_eq, wad_no, "Equalizer preamp gain [dB]");
    M_BindNum("snd_eq_low_gain", &default_low_gain, &snd_eq_low_gain, 0, -12,
              12, ss_eq, wad_no, "Equalizer low frequency range gain [dB]");
    M_BindNum("snd_eq_low_cutoff", &default_low_cutoff, &snd_eq_low_cutoff,
              200, 50, 800, ss_eq, wad_no,
              "Equalizer low cut-off frequency [Hz]");
    M_BindNum("snd_eq_mid1_gain", &default_mid1_gain, &snd_eq_mid1_gain, 0,
              -12, 12, ss_eq, wad_no,
              "Equalizer mid1 frequency range gain [dB]");
    M_BindNum("snd_eq_mid1_center", &default_mid1_center, &snd_eq_mid1_center,
              500, 200, 3000, ss_eq, wad_no,
              "Equalizer mid1 center frequency [Hz]");
    M_BindNum("snd_eq_mid1_width", &default_mid1_width, &snd_eq_mid1_width,
              100, 1, 100, ss_eq, wad_no,
              "Equalizer mid1 bandwidth [octave] (1 = 0.01; 100 = 1.0)");
    M_BindNum("snd_eq_mid2_gain", &default_mid2_gain, &snd_eq_mid2_gain, 0,
              -12, 12, ss_eq, wad_no,
              "Equalizer mid2 frequency range gain [dB]");
    M_BindNum("snd_eq_mid2_center", &default_mid2_center, &snd_eq_mid2_center,
              3000, 1000, 8000, ss_eq, wad_no,
              "Equalizer mid2 center frequency [Hz]");
    M_BindNum("snd_eq_mid2_width", &default_mid2_width, &snd_eq_mid2_width,
              100, 1, 100, ss_eq, wad_no,
              "Equalizer mid2 bandwidth [octave] (1 = 0.01; 100 = 1.0)");
    M_BindNum("snd_eq_high_gain", &default_high_gain, &snd_eq_high_gain, 0,
              -12, 12, ss_eq, wad_no,
              "Equalizer high frequency range gain [dB]");
    M_BindNum("snd_eq_high_cutoff", &default_high_cutoff, &snd_eq_high_cutoff,
              6000, 4000, 16000, ss_eq, wad_no,
              "Equalizer high cut-off frequency [Hz]");
}
