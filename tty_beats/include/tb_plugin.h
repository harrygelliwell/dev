/*
 * tb_plugin.h - the tty_beats insert-effect interface.
 *
 * A plugin is a shared object exporting one function, tb_plugin_entry(),
 * that returns a pointer to a static tb_plugin descriptor.
 *
 * Audio is always stereo, 32-bit float. `in` and `out` are distinct buffers.
 * create() and destroy() run on the control thread and may allocate.
 * set_param() and process() run on the audio thread: no allocation,
 * no locks, no I/O. set_param() receives values already clamped to [min, max].
 */
#ifndef TB_PLUGIN_H
#define TB_PLUGIN_H

#define TB_PLUGIN_API 1

#ifdef __cplusplus
#define TB_EXPORT extern "C" __attribute__((visibility("default")))
#else
#define TB_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
    const char* id;    /* "cutoff" - used in commands */
    const char* name;  /* "Cutoff" */
    const char* unit;  /* "Hz", "dB", "ms", "ratio", "%", or a hint like "0=lp 1=hp" */
    float min, max, def;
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
} tb_plugin;

#endif
