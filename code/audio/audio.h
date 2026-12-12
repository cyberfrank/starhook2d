#pragma once
#include "foundation/basic.h"

// Handle to one playing instance of a sound. `0` is never a valid voice.
typedef union Voice_Id {
    struct {
        uint32_t index;
        uint32_t generation;
    };
    uint64_t id;
} Voice_Id;

typedef enum Waveform_Type {
    WAVEFORM_SINE,
    WAVEFORM_SQUARE,
    WAVEFORM_TRIANGLE,
    WAVEFORM_SAWTOOTH,
    WAVEFORM_COUNT,
} Waveform_Type;

// A sound keeps its encoded file contents (wav, mp3 or flac) in memory. Each voice decodes them on
// the fly, which keeps long music tracks small.
typedef struct Sound {
    uint8_t *data;
    uint64_t size;
    bool failed;
} Sound;

typedef struct Sound_Asset_Descriptor {
    const void *data; // File contents owned by the asset catalog
    uint64_t size;
} Sound_Asset_Descriptor;

// Asset catalog callbacks for the `sounds` catalog
bool load_sound_asset(const void *data, uint64_t size, Sound_Asset_Descriptor *desc);
void load_sound_asset_complete(const Sound_Asset_Descriptor *desc, Sound *sound);
void free_sound_asset(Sound *sound);

// Opens the default playback device.
// If no device is available, an error is logged and playback calls do nothing.
void audio_create();

// Stops all voices and closes the playback device. Call before freeing the `sounds` asset catalog.
void audio_destroy();

// Starts voices whose sound finished loading and recycles voices that finished playing.
// Call once per frame, after `poll_async_assets()`.
void audio_update();

// Plays `sound` and returns its voice. A sound that is still loading starts playing once it's ready.
// Returns an invalid voice if the sound failed to load or all voices are busy.
Voice_Id audio_play(Asset_Id sound, float volume, float pitch, bool loop);

// Stops `voice`, fading it out over `fade_seconds`.
void audio_stop(Voice_Id voice, float fade_seconds);

// Stops all voices immediately.
void audio_stop_all();

void audio_set_master_volume(float volume);

// Generates a tone that sweeps from `frequency` to `end_frequency` (Hz) over `duration` seconds.
// Tones with identical parameters share one asset.
Asset_Id audio_make_tone(Waveform_Type waveform, float frequency, float end_frequency, float duration);
