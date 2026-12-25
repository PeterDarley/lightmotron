#ifndef PATTERNS_H
#define PATTERNS_H

#include "lighting.h"

/**
 * Pattern function type.
 *
 * Generates LED output for a single tick of an effect, over the LED indices
 * in `targets` (`target_count` entries, -1 = no LED there). For a 2D
 * pattern (pattern_is_2d()) that's the job's whole row-major grid; for a
 * row pattern it's one LED per position along the effect's axis, which
 * lighting_process_tick() then copies across the rest of the grid (see
 * "Row view" in lighting.c). `current_colors` is parallel to `targets`,
 * giving each target's current logical color - needed by patterns (wave,
 * cylon, phaser_strip) that fade the previous frame's color toward the
 * background rather than recomputing a static shape each tick.
 *
 * `job` is non-const because some patterns (phaser_strip) retain small bits
 * of per-cycle state (e.g. a random meeting point) directly on the job.
 *
 * Returns number of entries written to output array.
 */
typedef int (*pattern_fn_t)(active_job_t *job, const int *targets, int target_count,
                            uint32_t local_tick, const rgb_t *current_colors,
                            led_output_t *output, int max_output);

/**
 * Get a pattern function by name.
 */
pattern_fn_t pattern_get(const char *name);

/**
 * Get list of available pattern names.
 */
const char **pattern_get_names(int *count);

/* Individual pattern functions */
int pattern_solid(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_blink(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_pulse(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_fade_in(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_dissolve(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_breathe(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_wave(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_cylon(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_phaser_strip(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_rainbow(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_color_wipe(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_fire(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_gradient(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_warp_pulse(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_theater_chase(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_heartbeat(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_bouncing_ball(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);
int pattern_lava(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors, led_output_t *output, int max_output);

#endif /* PATTERNS_H */
