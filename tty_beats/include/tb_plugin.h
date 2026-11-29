/*
 * tb_plugin.h - the tty_beats insert-effect interface.
 *
 * A plugin is a shared object exporting one function, tb_plugin_entry(),
 * that returns a pointer to a static tb_plugin descriptor.
 *
 * Audio is always stereo, 32-bit float. `in` and `out` are distinct buffers.
 * create() and destroy() run on the control thread and may allocate.
 * set_param(), process() and the note functions run on the audio thread: no
 * allocation, no locks, no I/O. set_param() receives values clamped to [min, max].
 *
 * An instrument also has note_on/note_off (effects leave them NULL). It is the
 * first plugin of a synth track; its process() gets silence as input. With pitch()
 * the track's pitch (and LFOs on it) reaches the instrument as it is; without, it
 * transposes each note at its note_on by whole semitones.
 */
#ifndef TB_PLUGIN_H
#define TB_PLUGIN_H

#define TB_PLUGIN_API 8

#ifdef __cplusplus
#define TB_EXPORT extern "C" __attribute__((visibility("default")))
#else
#define TB_EXPORT __attribute__((visibility("default")))
#endif

/* Param flag: the param (unit "ms" or "Hz") also takes note values like 1/8,
 * 1/4d, 1/8t that follow the tempo, and Hz for a ms param (or the reverse). */
#define TB_PARAM_SYNC 1
/* Param flag: whole numbers only (voices, bits, a mode): set_param() always gets an integer value. */
#define TB_PARAM_INT 2

typedef struct {
    const char* id;    /* "cutoff" - used in commands */
    const char* name;  /* "Cutoff" */
    const char* unit;  /* "Hz", "dB", "ms", "ratio", "%", or a hint like "0=lp 1=hp" */
    float min, max, def;
    int flags;         /* TB_PARAM_SYNC, TB_PARAM_INT or 0 (may be left out) */
    const char* group; /* "osc", "filter", ... (may be left out): if any param has one, the TUI offers a grid view
                          with a row per group (in order of appearance) and a cell per param */
} tb_param_info;

/* Where the transport is. For a plugin that wants to sit in the song (a gate, a sweep): the same position
 * every time the song comes round. */
typedef struct {
    double beat;  /* the first frame of the next process() call, in beats (quarter notes) from the loop start */
    double bpm;
    int playing;  /* 0: stopped, `beat` stands still */
} tb_time;

typedef struct {
    int api;                  /* TB_PLUGIN_API */
    const char* name;
    const char* description;  /* one line, shown in `plugin info` */
    int num_params;
    const tb_param_info* params;

    void* (*create)(float sample_rate, int max_block);
    void  (*destroy)(void* self);
    void  (*set_param)(void* self, int index, float value);
    void  (*process)(void* self, const float* const* in, float* const* out, int frames);
    void  (*note_on)(void* self, int note, float velocity);  /* note: MIDI number, velocity 0..1 */
    void  (*note_off)(void* self, int note);
    void  (*pitch)(void* self, float semitones);  /* instrument, optional: the track's pitch, continuous (also fractions, also sounding notes) */
    const char* title;        /* optional: the heading line of the grid view, the name plus a very short catch-phrase */
    /* optional: does the group (a `group` name) sound right now? The grid view marks it with a dot. `values`: all params as
     * set, indexed like `params`. Called on the control thread, so it must not touch the instance. */
    int   (*group_active)(const float* values, const char* group);
    /* optional: called on the audio thread right before every process() with the transport. Within one block the
     * position moves on by bpm/60 beats per second, 1 / sample rate per frame. */
    void  (*time)(void* self, const tb_time* t);
} tb_plugin;

#endif
