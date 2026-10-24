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
 * first plugin of a synth track; its process() gets silence as input.
 */
#ifndef TB_PLUGIN_H
#define TB_PLUGIN_H

#define TB_PLUGIN_API 3

#ifdef __cplusplus
#define TB_EXPORT extern "C" __attribute__((visibility("default")))
#else
#define TB_EXPORT __attribute__((visibility("default")))
#endif

/* Param flag: the param (unit "ms" or "Hz") also takes note values like 1/8,
 * 1/4d, 1/8t that follow the tempo, and Hz for a ms param (or the reverse). */
#define TB_PARAM_SYNC 1

typedef struct {
    const char* id;    /* "cutoff" - used in commands */
    const char* name;  /* "Cutoff" */
    const char* unit;  /* "Hz", "dB", "ms", "ratio", "%", or a hint like "0=lp 1=hp" */
    float min, max, def;
    int flags;         /* TB_PARAM_SYNC or 0 (may be left out) */
} tb_param_info;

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
} tb_plugin;

#endif
