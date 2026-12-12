#include "audio.h"
#include "foundation/allocator.h"
#include "foundation/asset_catalog.h"
#include "foundation/log.h"
#include "foundation/sprintf.h"
#include <math.h>
#include <string.h>

// miniaudio allocates through `system_allocator`. Its free doesn't pass a size, so each block starts
// with a header that stores it. The header is 16 bytes to keep the 16-byte alignment malloc gives.
enum {
    AUDIO_ALLOCATION_HEADER_SIZE = 16,
};

static void *audio_malloc(size_t size)
{
    uint8_t *block = c_alloc(system_allocator, size + AUDIO_ALLOCATION_HEADER_SIZE);
    if (block == 0)
    {
        return 0;
    }
    *(uint64_t *)block = size;
    return block + AUDIO_ALLOCATION_HEADER_SIZE;
}

static void audio_free(void *p)
{
    if (p != 0)
    {
        uint8_t *block = (uint8_t *)p - AUDIO_ALLOCATION_HEADER_SIZE;
        c_free(system_allocator, block, *(uint64_t *)block + AUDIO_ALLOCATION_HEADER_SIZE);
    }
}

static void *audio_realloc(void *p, size_t size)
{
    if (p == 0)
    {
        return audio_malloc(size);
    }
    if (size == 0)
    {
        audio_free(p);
        return 0;
    }
    uint8_t *block = (uint8_t *)p - AUDIO_ALLOCATION_HEADER_SIZE;
    const uint64_t old_size = *(uint64_t *)block;
    block = c_realloc(system_allocator, block, old_size + AUDIO_ALLOCATION_HEADER_SIZE, size + AUDIO_ALLOCATION_HEADER_SIZE);
    if (block == 0)
    {
        return 0; // Like realloc(), the original block stays valid
    }
    *(uint64_t *)block = size;
    return block + AUDIO_ALLOCATION_HEADER_SIZE;
}

#define MA_MALLOC(size) audio_malloc(size)
#define MA_REALLOC(p, size) audio_realloc(p, size)
#define MA_FREE(p) audio_free(p)

// Sounds are loaded through the engine's asset catalog, so miniaudio's resource manager (and its
// job thread) is not needed.
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_ENCODING
#define MINIAUDIO_IMPLEMENTATION
#pragma warning(push, 0)
#include "miniaudio.h"
#pragma warning(pop)

enum {
    MAX_VOICES = 64,
};

typedef enum Voice_State {
    VOICE_STATE_FREE,
    VOICE_STATE_PENDING, // Waiting for the sound to finish loading
    VOICE_STATE_PLAYING,
} Voice_State;

typedef struct Voice {
    ma_sound sound;
    ma_decoder decoder;   // Reads straight from the sound asset's memory
    const uint8_t *data;  // The sound asset's memory while playing
    Asset_Id sound_id;
    float volume;
    float pitch;
    bool loop;
    Voice_State state;
    uint32_t generation;
} Voice;

static struct Audio {
    bool initialized;
    ma_engine engine;
    Voice voices[MAX_VOICES];
} audio;

static Voice *get_voice(Voice_Id voice_id)
{
    if (voice_id.index < MAX_VOICES)
    {
        Voice *voice = &audio.voices[voice_id.index];
        if (voice->state != VOICE_STATE_FREE && voice->generation == voice_id.generation)
        {
            return voice;
        }
    }
    return 0;
}

static void release_voice(Voice *voice)
{
    if (voice->state == VOICE_STATE_PLAYING)
    {
        // Returns once the audio thread no longer reads from the sound, so the decoder can go next
        ma_sound_uninit(&voice->sound);
        ma_decoder_uninit(&voice->decoder);
    }
    voice->data = 0;
    voice->state = VOICE_STATE_FREE;
}

static bool start_voice(Voice *voice, const Sound *sound)
{
    const ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 0, 0);
    if (ma_decoder_init_memory(sound->data, (size_t)sound->size, &config, &voice->decoder) != MA_SUCCESS)
    {
        return false;
    }

    // The engine converts channels and sample rate to match the device
    if (ma_sound_init_from_data_source(&audio.engine, &voice->decoder, MA_SOUND_FLAG_NO_SPATIALIZATION, 0, &voice->sound) != MA_SUCCESS)
    {
        ma_decoder_uninit(&voice->decoder);
        return false;
    }

    ma_sound_set_volume(&voice->sound, voice->volume);
    ma_sound_set_pitch(&voice->sound, voice->pitch);
    ma_sound_set_looping(&voice->sound, voice->loop);
    ma_sound_start(&voice->sound);

    voice->data = sound->data;
    voice->state = VOICE_STATE_PLAYING;
    return true;
}

bool load_sound_asset(const void *data, uint64_t size, Sound *sound)
{
    // Runs on the asset loader thread. Reject files that can't be decoded.
    ma_decoder decoder;
    const ma_decoder_config config = ma_decoder_config_init(ma_format_f32, 0, 0);
    if (ma_decoder_init_memory(data, (size_t)size, &config, &decoder) != MA_SUCCESS)
    {
        return false;
    }
    ma_decoder_uninit(&decoder);

    // The catalog frees the file contents after loading, so keep a copy for voices to decode from
    uint8_t *copy = c_alloc(system_allocator, size);
    memcpy(copy, data, size);
    *sound = (Sound) {
        .data = copy,
        .size = size,
    };
    return true;
}

void free_sound_asset(Sound *sound)
{
    if (sound->data == 0)
    {
        return;
    }

    // Voices decode straight from the sound's memory, so release them before it goes away
    for (uint32_t i = 0; i < MAX_VOICES; ++i)
    {
        Voice *voice = &audio.voices[i];
        if (voice->state == VOICE_STATE_PLAYING && voice->data == sound->data)
        {
            release_voice(voice);
        }
    }

    c_free(system_allocator, sound->data, sound->size);
    *sound = (Sound) { 0 };
}

void audio_create()
{
    const ma_result result = ma_engine_init(0, &audio.engine);
    if (result != MA_SUCCESS)
    {
        log_error("Failed to initialize audio: %s", ma_result_description(result));
        return;
    }

    audio.initialized = true;
    log_info("Audio initialized (%u Hz, %u channels)", ma_engine_get_sample_rate(&audio.engine), ma_engine_get_channels(&audio.engine));
}

void audio_destroy()
{
    if (!audio.initialized)
    {
        return;
    }

    audio_stop_all();
    ma_engine_uninit(&audio.engine);
    audio.initialized = false;
}

void audio_update()
{
    extern Asset_Catalog *sounds;

    for (uint32_t i = 0; i < MAX_VOICES; ++i)
    {
        Voice *voice = &audio.voices[i];
        if (voice->state == VOICE_STATE_PLAYING)
        {
            // Reached the end, or a fade-out from `audio_stop()` finished
            if (ma_sound_at_end(&voice->sound) || !ma_sound_is_playing(&voice->sound))
            {
                release_voice(voice);
            }
        }
        else if (voice->state == VOICE_STATE_PENDING)
        {
            const Sound *sound = asset_data(sounds, voice->sound_id);
            if (sound == 0 || sound->failed)
            {
                release_voice(voice);
            }
            else if (sound->data != 0 && !start_voice(voice, sound))
            {
                log_error("Failed to play sound %llu", voice->sound_id.id);
                release_voice(voice);
            }
    }
    }
}

Voice_Id audio_play(Asset_Id sound_id, float volume, float pitch, bool loop)
{
    extern Asset_Catalog *sounds;

    const Sound *sound = asset_data(sounds, sound_id);
    if (!audio.initialized || sound == 0 || sound->failed)
    {
        return (Voice_Id) { 0 };
    }

    uint32_t index = 0;
    while (index < MAX_VOICES && audio.voices[index].state != VOICE_STATE_FREE)
    {
        ++index;
    }

    if (index == MAX_VOICES)
    {
        static bool warned;
        if (!warned)
        {
            log_warn("All %d voices are busy, skipping sounds", MAX_VOICES);
            warned = true;
        }
        return (Voice_Id) { 0 };
    }

    Voice *voice = &audio.voices[index];
    if (++voice->generation == 0)
    {
        voice->generation = 1; // Keeps the handle from ever being `0`
    }
    voice->sound_id = sound_id;
    voice->volume = c_max(volume, 0.f);
    voice->pitch = c_max(pitch, 0.01f);
    voice->loop = loop;
    voice->state = VOICE_STATE_PENDING;

    // Starts now if the sound is loaded, otherwise in `audio_update()` once it is
    if (sound->data != 0 && !start_voice(voice, sound))
    {
        log_error("Failed to play sound %llu", sound_id.id);
        release_voice(voice);
        return (Voice_Id) { 0 };
    }

    return (Voice_Id) {
        .index = index,
        .generation = voice->generation,
    };
}

void audio_stop(Voice_Id voice_id, float fade_seconds)
{
    Voice *voice = get_voice(voice_id);
    if (voice == 0)
    {
        return;
    }

    if (voice->state == VOICE_STATE_PLAYING && fade_seconds > 0.f)
    {
        // `audio_update()` recycles the voice once the fade completes
        ma_sound_stop_with_fade_in_milliseconds(&voice->sound, (ma_uint64)(fade_seconds * 1000.f));
    }
    else
    {
        release_voice(voice);
    }
}

void audio_stop_all()
{
    for (uint32_t i = 0; i < MAX_VOICES; ++i)
    {
        release_voice(&audio.voices[i]);
    }
}

void audio_set_master_volume(float volume)
{
    if (audio.initialized)
    {
        ma_engine_set_volume(&audio.engine, c_max(volume, 0.f));
    }
}

// Tones are stored as 16-bit mono WAV files, so they play through the same decoder as loaded sounds
typedef struct Wav_Header {
    char riff_id[4];
    uint32_t riff_size;
    char wave_id[4];
    char fmt_id[4];
    uint32_t fmt_size;
    uint16_t format;
    uint16_t channels;
    uint32_t sample_rate;
    uint32_t byte_rate;
    uint16_t block_align;
    uint16_t bits_per_sample;
    char data_id[4];
    uint32_t data_size;
} Wav_Header;

Asset_Id audio_make_tone(Waveform_Type waveform, float frequency, float end_frequency, float duration)
{
    extern Asset_Catalog *sounds;

    static const ma_waveform_type waveform_types[WAVEFORM_COUNT] = {
        [WAVEFORM_SINE] = ma_waveform_type_sine,
        [WAVEFORM_SQUARE] = ma_waveform_type_square,
        [WAVEFORM_TRIANGLE] = ma_waveform_type_triangle,
        [WAVEFORM_SAWTOOTH] = ma_waveform_type_sawtooth,
    };

    const uint32_t sample_rate = audio.initialized ? ma_engine_get_sample_rate(&audio.engine) : 48000;
    const float max_frequency = (float)sample_rate * 0.5f;
    waveform = (uint32_t)waveform < WAVEFORM_COUNT ? waveform : WAVEFORM_SINE;
    frequency = c_clamp(frequency, 1.f, max_frequency);
    end_frequency = c_clamp(end_frequency, 1.f, max_frequency);
    duration = c_clamp(duration, 0.01f, 10.f);

    char name[128];
    c_print(name, sizeof(name), "<tone %d %g %g %g>", (int)waveform, frequency, end_frequency, duration);
    const Asset_Id asset_id = find_or_make_asset(sounds, name, 0);
    Sound *sound = asset_data(sounds, asset_id);
    if (sound->data != 0)
    {
        return asset_id;
    }

    const uint32_t num_frames = (uint32_t)(duration * (float)sample_rate);
    const uint32_t data_size = num_frames * (uint32_t)sizeof(int16_t);
    const uint64_t size = sizeof(Wav_Header) + data_size;
    uint8_t *data = c_alloc(system_allocator, size);

    *(Wav_Header *)data = (Wav_Header) {
        .riff_id = { 'R', 'I', 'F', 'F' },
        .riff_size = (uint32_t)size - 8,
        .wave_id = { 'W', 'A', 'V', 'E' },
        .fmt_id = { 'f', 'm', 't', ' ' },
        .fmt_size = 16,
        .format = 1, // PCM
        .channels = 1,
        .sample_rate = sample_rate,
        .byte_rate = sample_rate * (uint32_t)sizeof(int16_t),
        .block_align = sizeof(int16_t),
        .bits_per_sample = 16,
        .data_id = { 'd', 'a', 't', 'a' },
        .data_size = data_size,
    };
    int16_t *samples = (int16_t *)(data + sizeof(Wav_Header));

    const ma_waveform_config config = ma_waveform_config_init(ma_format_s16, 1, sample_rate, waveform_types[waveform], 0.5, frequency);
    ma_waveform generator;
    ma_waveform_init(&config, &generator);

    // Generate in short chunks so the frequency can sweep. An exponential sweep sounds even to the ear.
    const uint32_t chunk_frames = 64;
    for (uint32_t i = 0; i < num_frames; i += chunk_frames)
    {
        const double t = (double)i / (double)num_frames;
        ma_waveform_set_frequency(&generator, frequency * pow(end_frequency / frequency, t));
        ma_waveform_read_pcm_frames(&generator, samples + i, c_min(chunk_frames, num_frames - i), 0);
    }
    ma_waveform_uninit(&generator);

    // Fade in and out over 5 ms to avoid clicks
    const uint32_t fade_frames = c_min(sample_rate / 200, num_frames / 2);
    for (uint32_t i = 0; i < fade_frames; ++i)
    {
        const float gain = (float)i / (float)fade_frames;
        samples[i] = (int16_t)((float)samples[i] * gain);
        samples[num_frames - 1 - i] = (int16_t)((float)samples[num_frames - 1 - i] * gain);
    }

    *sound = (Sound) {
        .data = data,
        .size = size,
    };
    return asset_id;
}
