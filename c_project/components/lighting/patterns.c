#include "patterns.h"
#include "colors.h"
#include "esp_log.h"

#include <string.h>
#include <math.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* The animation tick runs at a fixed 40Hz (see animation.c); bouncing_ball
 * and lava divide their "speed" param (grid cells per second) by this to
 * get the fraction of a cell to move each tick. */
#define ANIMATION_TICKS_PER_SECOND 40.0f

static const char *TAG = "patterns";

static const char *pattern_names[] = {
    "solid", "blink", "pulse", "fade_in", "breathe", "wave", "cylon", "phaser_strip",
    "rainbow", "color_wipe", "fire", "gradient", "warp_pulse", "theater_chase", "heartbeat",
    "bouncing_ball", "lava", "dissolve"
};
static const int pattern_count = 18;

/* Max number of simultaneous wave "heads" pattern_wave will render (mirrors
 * the effect's "number" param). Extra heads beyond this are silently
 * dropped rather than overflowing a stack array. */
#define MAX_WAVE_HEADS 8

/* Scratch buffers for phaser_strip's converging left/right wave renders.
 * Static (not stack-allocated) to avoid a large per-tick stack footprint,
 * matching the "pre-allocated buffers" convention used by lighting.c's tick
 * processing. Safe because lighting_process_tick holds a mutex for the
 * whole tick and patterns are never called re-entrantly. */
static led_output_t phaser_left_buf[MAX_LEDS];
static led_output_t phaser_right_buf[MAX_LEDS];

int pattern_solid(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                  led_output_t *output, int max_output)
{
    (void)local_tick;
    (void)current_colors;

    rgb_t color = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    int count = 0;

    for (int i = 0; i < target_count && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = color;
        count++;
    }

    return count;
}

int pattern_blink(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                  led_output_t *output, int max_output)
{
    (void)current_colors;

    /* job->duration holds the blink "half period" (on-ticks == off-ticks),
     * matching Python's pattern_blink() which reads effect["duration"]
     * directly as half_period (with a default of 40, not a generic
     * pattern-duration default). Legacy "frequency" overrides are folded
     * into job->duration once at effect_resolve() time. */
    int duration = job->duration > 0 ? job->duration : 40;
    bool on = ((local_tick / duration) % 2) == 0;

    rgb_t color;
    if (on) {
        color = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    } else {
        color = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};
    }

    int count = 0;
    for (int i = 0; i < target_count && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = color;
        count++;
    }

    return count;
}

int pattern_pulse(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                  led_output_t *output, int max_output)
{
    (void)current_colors;

    /* Matches Python pattern_pulse(): on_ticks defaults to 10, period
     * defaults flatly to 40 (not derived from on_ticks). */
    int duration = job->duration > 0 ? job->duration : 10;
    int period = job->period > 0 ? job->period : 40;
    int phase = local_tick % period;
    bool on = phase < duration;

    rgb_t color;
    if (on) {
        color = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    } else {
        color = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};
    }

    int count = 0;
    for (int i = 0; i < target_count && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = color;
        count++;
    }

    return count;
}

int pattern_fade_in(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                    led_output_t *output, int max_output)
{
    (void)current_colors;

    int duration = job->duration > 0 ? job->duration : 40;
    rgb_t color_a = job->color_count > 0 ? job->colors[0] : (rgb_t){0, 0, 0};
    rgb_t color_b = job->color_count > 1 ? job->colors[1] : (rgb_t){255, 255, 255};

    float factor = (float)local_tick / (float)duration;
    if (factor > 1.0f) factor = 1.0f;

    rgb_t color = color_interpolate(color_a, color_b, factor);

    int count = 0;
    for (int i = 0; i < target_count && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = color;
        count++;
    }

    return count;
}

/* Order in which pattern_dissolve's LEDs start fading: dissolve_order[k] is
 * the target position of the k-th LED to start. Rebuilt from the job's seed
 * every tick (an O(n) shuffle), so the job itself needn't carry a MAX_LEDS
 * array. Static for the same reason as phaser_left_buf above. */
static int dissolve_order[MAX_LEDS];

/* Small xorshift PRNG so the shuffle is reproducible from a seed (rand()
 * would give a different order every tick). */
static uint32_t dissolve_next(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

/* Random LEDs fade from colors[0] to colors[1] one at a time until all of
 * them have. LED starts are spread evenly over the duration in a random
 * order, each LED fades over `period` ticks, and the last one finishes at
 * `duration`; after that everything holds at colors[1], like fade_in. */
int pattern_dissolve(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                     led_output_t *output, int max_output)
{
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds > max_output) num_leds = max_output;
    if (num_leds > MAX_LEDS) num_leds = MAX_LEDS;
    if (num_leds <= 0) return 0;

    int duration = job->duration > 0 ? job->duration : 40;
    /* Each LED's own fade time; defaults to a quarter of the duration and
     * can't exceed it (at the maximum every LED fades together). */
    int fade_ticks = job->period > 0 ? job->period : duration / 4;
    if (fade_ticks < 1) fade_ticks = 1;
    if (fade_ticks > duration) fade_ticks = duration;

    rgb_t color_a = job->color_count > 0 ? job->colors[0] : (rgb_t){0, 0, 0};
    rgb_t color_b = job->color_count > 1 ? job->colors[1] : (rgb_t){255, 255, 255};

    if (!job->dissolve_seed_set || local_tick < job->dissolve_last_tick) {
        job->dissolve_seed = ((uint32_t)rand() << 16) ^ (uint32_t)rand() ^ 0x9E3779B9u;
        if (job->dissolve_seed == 0) job->dissolve_seed = 1; /* xorshift needs nonzero */
        job->dissolve_seed_set = true;
    }
    job->dissolve_last_tick = local_tick;

    /* Fisher-Yates shuffle of 0..num_leds-1 from the seed. */
    uint32_t state = job->dissolve_seed;
    for (int i = 0; i < num_leds; i++) dissolve_order[i] = i;
    for (int i = num_leds - 1; i > 0; i--) {
        int j = (int)(dissolve_next(&state) % (uint32_t)(i + 1));
        int tmp = dissolve_order[i];
        dissolve_order[i] = dissolve_order[j];
        dissolve_order[j] = tmp;
    }

    /* Start ticks are spread over [0, duration - fade_ticks]. */
    float start_span = (float)(duration - fade_ticks);
    float step = num_leds > 1 ? start_span / (float)(num_leds - 1) : 0.0f;

    for (int k = 0; k < num_leds; k++) {
        int pos = dissolve_order[k];
        float factor = ((float)local_tick - step * (float)k) / (float)fade_ticks;
        if (factor < 0.0f) factor = 0.0f;
        if (factor > 1.0f) factor = 1.0f;
        output[pos].led_index = targets[pos];
        output[pos].color = color_interpolate(color_a, color_b, factor);
    }
    return num_leds;
}

int pattern_breathe(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                    led_output_t *output, int max_output)
{
    (void)current_colors;

    int duration = job->duration > 0 ? job->duration : 40;
    rgb_t color_a = job->color_count > 0 ? job->colors[0] : (rgb_t){0, 0, 0};
    rgb_t color_b = job->color_count > 1 ? job->colors[1] : (rgb_t){255, 255, 255};

    /* Sine wave oscillation - matches Python: (sin(2*pi*tick/duration)+1)/2,
     * no phase shift (breathe starts at the midpoint, rising). */
    float phase = (float)(local_tick % duration) / (float)duration;
    float factor = (sinf(2.0f * (float)M_PI * phase) + 1.0f) / 2.0f;

    rgb_t color = color_interpolate(color_a, color_b, factor);

    int count = 0;
    for (int i = 0; i < target_count && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = color;
        count++;
    }

    return count;
}

/**
 * Return the head LED position (as a float) for a wave at the given phase,
 * mirroring PatternMixin._wave_head_position().
 */
static float wave_head_position(int num_leds, int cycle_ticks, int phase, bool reverse)
{
    float position;
    if (cycle_ticks > 1) {
        position = (float)phase * (float)(num_leds - 1) / (float)(cycle_ticks - 1);
    } else {
        position = (float)(num_leds - 1);
    }

    if (reverse) position = (float)(num_leds - 1) - position;
    return position;
}

/**
 * Render one or more wave comets with sub-pixel smoothing, mirroring
 * PatternMixin._render_wave(). Every target LED is written: LEDs not under a
 * head fade the previous frame's color (from current_colors) toward
 * color1/color2 by one step; LEDs under a head (or its sub-pixel neighbor)
 * are brightened toward color2.
 */
static int render_wave(const int *targets, int target_count, const rgb_t *current_colors,
                        const float *head_positions, int head_count,
                        int width, float ticks_per_led,
                        rgb_t color1, rgb_t color2, bool reverse,
                        led_output_t *output, int max_output)
{
    if (target_count > max_output) target_count = max_output;

    float fade_ticks = width * ticks_per_led;
    if (fade_ticks < 1.0f) fade_ticks = 1.0f;
    float step_r = ((float)color2.r - (float)color1.r) / fade_ticks;
    float step_g = ((float)color2.g - (float)color1.g) / fade_ticks;
    float step_b = ((float)color2.b - (float)color1.b) / fade_ticks;

    int lo_r = color1.r < color2.r ? color1.r : color2.r;
    int hi_r = color1.r > color2.r ? color1.r : color2.r;
    int lo_g = color1.g < color2.g ? color1.g : color2.g;
    int hi_g = color1.g > color2.g ? color1.g : color2.g;
    int lo_b = color1.b < color2.b ? color1.b : color2.b;
    int hi_b = color1.b > color2.b ? color1.b : color2.b;

    for (int i = 0; i < target_count; i++) {
        float r = (float)current_colors[i].r - step_r;
        float g = (float)current_colors[i].g - step_g;
        float b = (float)current_colors[i].b - step_b;
        if (r < lo_r) r = (float)lo_r;
        if (r > hi_r) r = (float)hi_r;
        if (g < lo_g) g = (float)lo_g;
        if (g > hi_g) g = (float)hi_g;
        if (b < lo_b) b = (float)lo_b;
        if (b > hi_b) b = (float)hi_b;

        output[i].led_index = targets[i];
        output[i].color = (rgb_t){ (uint8_t)r, (uint8_t)g, (uint8_t)b };
    }

    int fill_count = 1;
    if (ticks_per_led > 0.0f) {
        int fc = (int)ceilf(1.0f / ticks_per_led);
        if (fc > fill_count) fill_count = fc;
    }

    for (int h = 0; h < head_count; h++) {
        float head_position = head_positions[h];
        int head_index;
        float sub_position;

        if (!reverse) {
            head_index = (int)floorf(head_position);
            sub_position = head_position - (float)head_index;
        } else {
            head_index = (int)ceilf(head_position);
            sub_position = (float)head_index - head_position;
        }

        if (head_index < 0 || head_index >= target_count) continue;

        for (int offset = 0; offset < fill_count; offset++) {
            int fill_idx = !reverse ? head_index - offset : head_index + offset;
            if (fill_idx >= 0 && fill_idx < target_count) {
                output[fill_idx].led_index = targets[fill_idx];
                output[fill_idx].color = color2;
            }
        }

        if (!reverse) {
            if (head_index + 1 < target_count && sub_position > 0.0f) {
                output[head_index + 1].led_index = targets[head_index + 1];
                output[head_index + 1].color = color_interpolate(color1, color2, sub_position);
            }
        } else {
            if (head_index - 1 >= 0 && sub_position > 0.0f) {
                output[head_index - 1].led_index = targets[head_index - 1];
                output[head_index - 1].color = color_interpolate(color1, color2, sub_position);
            }
        }
    }

    return target_count;
}

/**
 * Compute Python's `(tick_number - 1) % modulus`, which is always
 * non-negative even when tick_number is 0 (Python's % never returns
 * negative for a positive modulus). local_tick is unsigned, so the
 * subtraction is done in a signed 64-bit domain to avoid wraparound.
 */
static int phase_from_tick_minus_one(uint32_t local_tick, int modulus)
{
    if (modulus <= 0) return 0;
    int64_t signed_tick = (int64_t)local_tick - 1;
    int64_t phase = signed_tick % modulus;
    if (phase < 0) phase += modulus;
    return (int)phase;
}

int pattern_wave(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                 led_output_t *output, int max_output)
{
    int number = job->number > 0 ? job->number : 1;
    int width = job->width > 0 ? job->width : 5;
    bool reverse = job->reverse;
    rgb_t color1 = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t color2 = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};

    int num_leds = target_count;
    int cycle_ticks = job->duration > 0 ? job->duration : 40;
    int phase = phase_from_tick_minus_one(local_tick, cycle_ticks);
    float ticks_per_led = (float)cycle_ticks / (float)(num_leds > 1 ? num_leds - 1 : 1);

    /* Note: cycle-completion bookkeeping (job->cycles/cycles_completed) is
     * handled centrally in lighting_process_tick() rather than per-pattern
     * like Python's self._count_cycle() call at phase==0. */

    int spacing = number > 0 ? cycle_ticks / number : cycle_ticks;
    if (spacing < 1) spacing = 1;

    int head_count = number > MAX_WAVE_HEADS ? MAX_WAVE_HEADS : number;
    float head_positions[MAX_WAVE_HEADS];
    for (int p = 0; p < head_count; p++) {
        int peak_phase = (phase + p * spacing) % cycle_ticks;
        head_positions[p] = wave_head_position(num_leds, cycle_ticks, peak_phase, reverse);
    }

    return render_wave(targets, target_count, current_colors, head_positions, head_count, width, ticks_per_led,
                        color1, color2, reverse, output, max_output);
}

int pattern_cylon(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                  led_output_t *output, int max_output)
{
    int width = job->width > 0 ? job->width : 5;
    rgb_t color1 = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t color2 = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};

    int num_leds = target_count;
    int one_way_ticks = job->duration > 0 ? job->duration : 40;
    int cycle_ticks = one_way_ticks * 2;
    int phase = phase_from_tick_minus_one(local_tick, cycle_ticks);
    float ticks_per_led = (float)one_way_ticks / (float)(num_leds > 1 ? num_leds - 1 : 1);

    bool reverse;
    float head_position;
    if (phase < one_way_ticks) {
        reverse = false;
        head_position = wave_head_position(num_leds, one_way_ticks, phase, false);
    } else {
        reverse = true;
        head_position = wave_head_position(num_leds, one_way_ticks, phase - one_way_ticks, true);
    }

    return render_wave(targets, target_count, current_colors, &head_position, 1, width, ticks_per_led,
                        color1, color2, reverse, output, max_output);
}

int pattern_phaser_strip(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                         led_output_t *output, int max_output)
{
    int width = job->width > 0 ? job->width : 5;
    rgb_t color1 = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t color2 = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};

    int num_leds = target_count;
    if (num_leds < 3) return 0;

    int cycle_ticks = job->duration > 0 ? job->duration : 40;
    float ticks_per_led = (float)cycle_ticks / (float)(num_leds - 1);
    int fade_ticks = (int)(width * ticks_per_led);
    if (fade_ticks < 1) fade_ticks = 1;
    int total_ticks = cycle_ticks + fade_ticks;

    int phase = phase_from_tick_minus_one(local_tick, total_ticks);

    /* Known gap vs Python: when this effect finishes (job->cycles reached),
     * Python records a "passthrough" target (the meeting point) so a
     * downstream after/inherit_target effect can continue from it. That
     * scene-entry chaining lives in lighting.c/effects.c and is not
     * implemented here (see report). */
    if (!job->retained_meet_set || phase == 0) {
        int range = num_leds - 2; /* random(1, num_leds - 2) inclusive */
        job->retained_meet_index = 1 + (range > 0 ? (rand() % range) : 0);
        job->retained_meet_set = true;
    }
    int meet_index = job->retained_meet_index;

    if (phase < cycle_ticks) {
        float left_pos, right_pos;
        if (cycle_ticks > 1) {
            left_pos = (float)phase * (float)meet_index / (float)(cycle_ticks - 1);
            right_pos = (float)(num_leds - 1) -
                        (float)phase * (float)(num_leds - 1 - meet_index) / (float)(cycle_ticks - 1);
        } else {
            left_pos = (float)meet_index;
            right_pos = (float)meet_index;
        }

        int n = render_wave(targets, target_count, current_colors, &left_pos, 1, width, ticks_per_led,
                             color1, color2, false, phaser_left_buf, MAX_LEDS);
        render_wave(targets, target_count, current_colors, &right_pos, 1, width, ticks_per_led,
                    color1, color2, true, phaser_right_buf, MAX_LEDS);

        if (n > max_output) n = max_output;
        for (int i = 0; i < n; i++) {
            int sum_left = phaser_left_buf[i].color.r + phaser_left_buf[i].color.g + phaser_left_buf[i].color.b;
            int sum_right = phaser_right_buf[i].color.r + phaser_right_buf[i].color.g + phaser_right_buf[i].color.b;
            output[i] = (sum_right > sum_left) ? phaser_right_buf[i] : phaser_left_buf[i];
        }
        return n;
    }

    int fade_phase = phase - cycle_ticks;
    if (fade_phase < fade_ticks - 1) {
        float pos = (float)meet_index;
        return render_wave(targets, target_count, current_colors, &pos, 1, width, ticks_per_led,
                            color1, color2, false, output, max_output);
    }

    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = color1;
        count++;
    }
    return count;
}

/* ---------------------------------------------------------------------
 * New patterns (mirror the pattern_*() additions in lib/lighting/patterns.py).
 * Cycle counting is handled centrally by lighting_process_tick() from
 * duration/period, so these only compute the per-tick visual - matching the
 * Python per-tick math and defaults exactly.
 * ------------------------------------------------------------------- */

int pattern_rainbow(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                    led_output_t *output, int max_output)
{
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds == 0) return 0;

    int cycle_ticks = job->duration > 0 ? job->duration : 80;
    int repeats = job->number > 0 ? job->number : 1;
    float saturation = job->saturation;
    if (saturation < 0.0f) saturation = 0.0f;
    if (saturation > 1.0f) saturation = 1.0f;

    float base_hue = (float)(local_tick % cycle_ticks) / (float)cycle_ticks;

    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        float hue = base_hue + ((float)i / (float)num_leds) * (float)repeats;
        output[count].led_index = targets[i];
        output[count].color = color_from_hsv(hue, saturation, 1.0f);
        count++;
    }
    return count;
}

int pattern_color_wipe(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                       led_output_t *output, int max_output)
{
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds == 0) return 0;

    rgb_t color_a = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t color_b = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};

    int fill_ticks = job->duration > 0 ? job->duration : 40;
    int total = fill_ticks * 2;
    int phase = (int)((local_tick + total - 1) % total);

    int filled;
    rgb_t primary, background;
    if (phase < fill_ticks) {
        filled = (int)((float)(phase + 1) / (float)fill_ticks * num_leds);
        primary = color_a; background = color_b;
    } else {
        filled = (int)((float)(phase - fill_ticks + 1) / (float)fill_ticks * num_leds);
        primary = color_b; background = color_a;
    }

    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = (i < filled) ? primary : background;
        count++;
    }
    return count;
}

/* Per-physical-LED heat buffer for the fire pattern. Global (indexed by
 * led_index) so multiple fire effects on different ranges each keep their own
 * heat without per-job storage; two fire effects on the SAME LEDs would share
 * cells, which is a nonsensical config. */
static uint8_t fire_heat[MAX_LEDS];
static uint8_t fire_scratch[MAX_LEDS];

int pattern_fire(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                 led_output_t *output, int max_output)
{
    (void)local_tick;
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds == 0) return 0;

    int cooling = job->cooling;
    int sparking = job->sparking;

    /* Gather this range's heat into a contiguous scratch array (target order). */
    for (int i = 0; i < num_leds; i++) {
        int idx = targets[i];
        fire_scratch[i] = (idx >= 0 && idx < MAX_LEDS) ? fire_heat[idx] : 0;
    }

    /* Cool every cell a little. */
    int cool_max = ((cooling * 10) / num_leds) + 2;
    for (int i = 0; i < num_leds; i++) {
        int cooled = fire_scratch[i] - (rand() % (cool_max + 1));
        fire_scratch[i] = cooled < 0 ? 0 : (uint8_t)cooled;
    }

    /* Heat drifts up (diffuses toward the far end). */
    for (int i = num_leds - 1; i >= 2; i--) {
        fire_scratch[i] = (uint8_t)((fire_scratch[i - 1] + fire_scratch[i - 2] + fire_scratch[i - 2]) / 3);
    }

    /* Randomly ignite new sparks near the base. */
    if ((rand() % 256) < sparking) {
        int spark = rand() % (num_leds < 7 ? num_leds : 7);
        int heated = fire_scratch[spark] + (160 + (rand() % 96));
        fire_scratch[spark] = heated > 255 ? 255 : (uint8_t)heated;
    }

    /* Write heat back and emit colors. */
    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        int idx = targets[i];
        if (idx >= 0 && idx < MAX_LEDS) fire_heat[idx] = fire_scratch[i];
        output[count].led_index = idx;
        output[count].color = color_heat(fire_scratch[i]);
        count++;
    }
    return count;
}

int pattern_gradient(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                     led_output_t *output, int max_output)
{
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds == 0) return 0;

    /* gradient uses all provided colors (min 2), looping around. */
    int segments = job->color_count >= 2 ? job->color_count : 2;

    int scroll_ticks = job->duration;
    float offset = 0.0f;
    if (scroll_ticks > 0) {
        offset = (float)(local_tick % scroll_ticks) / (float)scroll_ticks;
    }

    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        float position = ((float)i / (float)num_leds) + offset;
        position -= floorf(position);
        float scaled = position * (float)segments;
        int index = (int)scaled % segments;
        int next = (index + 1) % segments;
        rgb_t ca = index < job->color_count ? job->colors[index] : (rgb_t){255, 255, 255};
        rgb_t cb = next < job->color_count ? job->colors[next] : (rgb_t){0, 0, 0};
        output[count].led_index = targets[i];
        output[count].color = color_interpolate(ca, cb, scaled - floorf(scaled));
        count++;
    }
    return count;
}

int pattern_warp_pulse(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                       led_output_t *output, int max_output)
{
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds == 0) return 0;

    rgb_t foreground = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t background = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};
    int width = job->width > 0 ? job->width : 4;
    int period = job->period > 0 ? job->period : 40;

    int phase = (int)((local_tick + period - 1) % period);
    float center = (float)(num_leds - 1) / 2.0f;
    float radius = ((float)phase / (float)period) * (center + 1.0f);

    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        float edge_distance = fabsf(fabsf((float)i - center) - radius);
        rgb_t color;
        if (edge_distance <= (float)width) {
            float brightness = 1.0f - (edge_distance / (float)(width + 1));
            color = color_interpolate(background, foreground, brightness);
        } else {
            color = background;
        }
        output[count].led_index = targets[i];
        output[count].color = color;
        count++;
    }
    return count;
}

int pattern_theater_chase(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                          led_output_t *output, int max_output)
{
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds == 0) return 0;

    rgb_t dot = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t background = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};
    int spacing = job->spacing >= 2 ? job->spacing : 3;
    int dot_width = job->width > 0 ? job->width : 1;
    int speed = job->duration > 0 ? job->duration : 6;

    int step = (int)(local_tick / speed);
    if (job->reverse) step = -step;

    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        int position = ((i - step) % spacing + spacing) % spacing;
        output[count].led_index = targets[i];
        output[count].color = (position < dot_width) ? dot : background;
        count++;
    }
    return count;
}

int pattern_heartbeat(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                      led_output_t *output, int max_output)
{
    (void)current_colors;

    int num_leds = target_count;
    if (num_leds == 0) return 0;

    rgb_t beat = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t background = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};
    int period = job->period > 0 ? job->period : 50;
    int phase = (int)((local_tick + period - 1) % period);
    int thump_width = period / 12;
    if (thump_width < 2) thump_width = 2;

    float first = 0.0f, second = 0.0f;
    int d1 = abs(phase - thump_width);
    if (d1 < thump_width) first = 1.0f - (float)d1 / (float)thump_width;
    int d2 = abs(phase - thump_width * 3);
    if (d2 < thump_width) second = (1.0f - (float)d2 / (float)thump_width) * 0.7f;

    float intensity = first > second ? first : second;
    rgb_t color = color_interpolate(background, beat, intensity);

    int count = 0;
    for (int i = 0; i < num_leds && count < max_output; i++) {
        output[count].led_index = targets[i];
        output[count].color = color;
        count++;
    }
    return count;
}

/* Linear 0..1 falloff (1 at a glow's center, 0 at its edge) eased to a
 * smoothstep, so the glow's contribution reaches zero with zero slope
 * instead of cutting off abruptly at its edge. */
static inline float smoothstep_falloff(float linear_falloff)
{
    return linear_falloff * linear_falloff * (3.0f - 2.0f * linear_falloff);
}

/* Per-LED temporal smoothing for the 2D glow patterns: an exponential
 * moving average, plus output hysteresis measured in *displayed* units (see
 * leds_displayed_level()) because the strip's brightness curve compresses
 * raw 1-16 into a single displayed step -- a raw-unit dead band would be
 * too small at the dim end and pure lag at the bright end. The average is
 * kept as float so a small persistent difference can't stall on integer
 * truncation. One buffer shared by all jobs (like lighting.c's
 * logical_colors[]): only one pattern writes a given LED at a time. */
#define GLOW_SMOOTH_HYSTERESIS 0.6f
#define GLOW_EDGE_BAND 0.2f /* see color_interpolate_visible_soft_edge() */
#define GLOW_SMOOTH_ALPHA 0.35f /* weight given to this tick's raw color; lower = smoother but slower to react */

typedef struct {
    float r, g, b;          /* running average (unrounded) */
    uint8_t er, eg, eb;     /* last value actually emitted */
    bool valid;
} glow_state_t;

static glow_state_t s_glow_state[MAX_LEDS];

static inline uint8_t glow_emit(float avg, uint8_t last)
{
    float shown_avg = leds_displayed_level(avg);
    float shown_last = leds_displayed_level((float)last);
    if (fabsf(shown_avg - shown_last) < GLOW_SMOOTH_HYSTERESIS) return last;
    return (uint8_t)(avg + 0.5f);
}

static rgb_t glow_smooth(int led_index, rgb_t raw)
{
    if (led_index < 0 || led_index >= MAX_LEDS) return raw;

    glow_state_t *prev = &s_glow_state[led_index];
    if (!prev->valid) {
        prev->r = raw.r;
        prev->g = raw.g;
        prev->b = raw.b;
        prev->er = raw.r;
        prev->eg = raw.g;
        prev->eb = raw.b;
        prev->valid = true;
        return raw;
    }

    prev->r += ((float)raw.r - prev->r) * GLOW_SMOOTH_ALPHA;
    prev->g += ((float)raw.g - prev->g) * GLOW_SMOOTH_ALPHA;
    prev->b += ((float)raw.b - prev->b) * GLOW_SMOOTH_ALPHA;

    prev->er = glow_emit(prev->r, prev->er);
    prev->eg = glow_emit(prev->g, prev->eg);
    prev->eb = glow_emit(prev->b, prev->eb);

    rgb_t out = { prev->er, prev->eg, prev->eb };
    return out;
}

/*
 * A single LED "ball" bounces around the target's grid (a 2D range's own
 * layout, or a single row for any other target -- see
 * effect_resolve_target()), elastically off the virtual grid's edges --
 * including gap rows/columns that have no real LED, since the ball moves
 * through full grid space and just doesn't light up a cell that has
 * nothing wired there. Each bounce also nudges the ball's direction by a
 * random -10..+10 degrees, so the path doesn't repeat.
 *
 * Speed is job->speed, in grid cells per second (higher is faster) -- its
 * own dedicated control rather than reusing the generic "duration" ticks-
 * per-step field other patterns use, since "bigger duration = slower"
 * reads backwards for something explicitly called Speed. The ball moves a
 * fraction of a cell (speed / ANIMATION_TICKS_PER_SECOND) every tick rather
 * than a whole cell every N ticks, so motion is smooth at any speed instead
 * of visibly stepping; each LED's brightness is still a distance-based
 * falloff from the ball's (fractional) center, so the glow interpolates
 * between LEDs too.
 *
 * targets here is a dense row-major grid (target_count ==
 * job->grid_width * job->grid_height): targets[row*width+col] is that
 * cell's real LED index, or -1 for a gap. Built by effect_resolve_target().
 */
int pattern_bouncing_ball(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                          led_output_t *output, int max_output)
{
    (void)current_colors;

    int width = job->grid_width;
    int height = job->grid_height;
    if (width <= 0 || height <= 0 || target_count == 0) return 0;

    rgb_t color = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 255, 255};
    rgb_t background = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};
    float radius = job->ball_radius > 0.1f ? job->ball_radius : 0.1f;
    float speed = job->speed > 0.0f ? job->speed : 5.0f; /* grid cells per second */
    float step = speed / ANIMATION_TICKS_PER_SECOND; /* fraction of a cell moved this tick */

    float max_x = (float)(width - 1);
    float max_y = (float)(height - 1);

    if (!job->ball_init) {
        job->ball_x = max_x / 2.0f;
        job->ball_y = max_y / 2.0f;
        job->ball_init = true;
        job->ball_aimed_at = job->orientation + 1.0f; /* force the aim below */
    }
    /* The ball launches in the effect's orientation; changing the
     * orientation (live edit) re-aims it from wherever it is now. */
    if (job->orientation != job->ball_aimed_at) {
        job->ball_angle = job->orientation;
        job->ball_aimed_at = job->orientation;
    }

    if (local_tick > 0) {
        float rad = job->ball_angle * (float)M_PI / 180.0f;
        float dir_x = cosf(rad);
        float dir_y = sinf(rad);
        /* On a single row (or column) there's no room to move along the
         * flat axis: put the whole step along the other one, so the ball
         * ping-pongs at full speed instead of bouncing off the flat axis
         * every tick. */
        if (height == 1) {
            dir_x = width > 1 ? (dir_x >= 0.0f ? 1.0f : -1.0f) : 0.0f;
            dir_y = 0.0f;
        } else if (width == 1) {
            dir_x = 0.0f;
            dir_y = dir_y >= 0.0f ? 1.0f : -1.0f;
        }
        float nx = job->ball_x + dir_x * step;
        float ny = job->ball_y + dir_y * step;
        bool bounced = false;

        if (nx < 0.0f || nx > max_x) {
            job->ball_angle = 180.0f - job->ball_angle;
            nx = job->ball_x; /* hold this axis for this step; the reflected (and soon jittered) angle takes over next step */
            bounced = true;
        }
        if (ny < 0.0f || ny > max_y) {
            job->ball_angle = -job->ball_angle;
            ny = job->ball_y;
            bounced = true;
        }
        if (bounced) {
            float jitter = ((float)(rand() % 2001) / 100.0f) - 10.0f; /* -10.00..+10.00 degrees */
            job->ball_angle = fmodf(job->ball_angle + jitter, 360.0f);
            if (job->ball_angle < 0.0f) job->ball_angle += 360.0f;
        }

        job->ball_x = nx;
        job->ball_y = ny;
    }

    float ball_x = job->ball_x;
    float ball_y = job->ball_y;

    /* Every real LED in the grid must get an output entry each tick, lit or
     * not: lighting_process_tick() only overwrites logical_colors[] for
     * indices a pattern actually emits (lighting.c), so a cell this pattern
     * stops reporting once the ball moves away keeps showing its last color
     * forever instead of turning off -- the exact "glow stays on" bug this
     * fixes. Solid/wipe-style patterns don't hit this because they always
     * cover their whole target; a moving, radius-limited glow must emit
     * the background color explicitly instead of skipping out-of-range
     * cells. */
    int count = 0;
    for (int cell = 0; cell < target_count && count < max_output; cell++) {
        int led = targets[cell];
        if (led < 0) continue; /* gap cell -- nothing wired here */

        int row = cell / width;
        int col = cell % width;
        float dx = (float)col - ball_x;
        float dy = (float)row - ball_y;
        float dist_sq = dx * dx + dy * dy;
        /* 1 at center, 0 (background) at/beyond the glow's edge */
        float falloff = (dist_sq > radius * radius) ? 0.0f : smoothstep_falloff(1.0f - (sqrtf(dist_sq) / radius));

        output[count].led_index = led;
        /* _visible_: a dim glow edge (or the whole ball at low system
         * brightness) would otherwise round to 0 after the strip's curve and
         * brightness scale -- see colors.h. */
        rgb_t raw_color = color_interpolate_visible_soft_edge(background, color, falloff, GLOW_EDGE_BAND);
        output[count].color = glow_smooth(led, raw_color);
        count++;
    }
    return count;
}

/*
 * A handful of dim blobs of varying size and speed drift across the
 * target's grid, in roughly the same direction (each blob heads in the
 * effect's orientation plus its own fixed -10..+10 degree offset -- not
 * rejittered per bounce, since blobs don't bounce here: they wrap around the grid's
 * edges, which reads as continuous drifting rather than a billiard-ball
 * bounce, a better fit for a lava-lamp look). Blobs blend additively where
 * they overlap, so each blob's own peak brightness (at its own center) is
 * randomized between half and all of its *share* of full brightness
 * (1.0 / blob_count): every blob at its peak and perfectly overlapping sums
 * to exactly full brightness. A lone blob therefore glows at up to its own
 * share -- more blobs configured means each one, alone, is dimmer.
 *
 * Blob state (position/heading/speed/size/brightness) is persisted on the
 * job (job->lava_blobs[], see lighting.h) and initialized once on the
 * job's first tick, same convention as bouncing_ball's ball_x/y/angle. Each
 * blob moves a fraction of a cell every tick, so drifting is smooth at any
 * speed; each LED's brightness is a distance-based falloff from a blob's
 * (fractional) center, so the glow interpolates between LEDs too.
 *
 * targets here is the same dense row-major grid described on
 * pattern_bouncing_ball above.
 */
int pattern_lava(active_job_t *job, const int *targets, int target_count, uint32_t local_tick, const rgb_t *current_colors,
                  led_output_t *output, int max_output)
{
    (void)current_colors;

    int width = job->grid_width;
    int height = job->grid_height;
    if (width <= 0 || height <= 0 || target_count == 0) return 0;

    rgb_t blob_color = job->color_count > 0 ? job->colors[0] : (rgb_t){255, 80, 0};
    rgb_t background = job->color_count > 1 ? job->colors[1] : (rgb_t){0, 0, 0};
    float max_radius = job->ball_radius > 0.1f ? job->ball_radius : 2.5f;
    float base_speed = job->speed > 0.0f ? job->speed : 4.0f; /* grid cells per second */
    int blob_count = job->number > 0 ? job->number : 5;
    if (blob_count > MAX_LAVA_BLOBS) blob_count = MAX_LAVA_BLOBS;
    float brightness_share = 1.0f / (float)blob_count; /* each blob's slice of full brightness */

    if (!job->lava_init) {
        for (int i = 0; i < MAX_LAVA_BLOBS; i++) {
            lava_blob_t *b = &job->lava_blobs[i];
            b->x = (float)(rand() % width);
            b->y = (float)(rand() % height);
            b->angle_offset = ((float)(rand() % 2001) / 100.0f) - 10.0f; /* -10.00..+10.00 degrees */
            b->speed_factor = 0.5f + ((float)(rand() % 151) / 100.0f); /* 0.5x - 2.0x -- "various speeds" */
            float size_factor = 0.4f + ((float)(rand() % 61) / 100.0f); /* 0.4x - 1.0x -- "various sizes" */
            b->radius = max_radius * size_factor;
            b->brightness = brightness_share * (0.5f + 0.5f * ((float)(rand() % 1001) / 1000.0f)); /* 0.5x - 1.0x of its share */
        }
        job->lava_init = true;
    }

    if (local_tick > 0) {
        for (int i = 0; i < blob_count; i++) {
            lava_blob_t *b = &job->lava_blobs[i];
            /* From job->speed every tick (not cached on the blob) so a live
             * speed edit takes effect immediately. */
            float step = (base_speed * b->speed_factor) / ANIMATION_TICKS_PER_SECOND; /* fraction of a cell moved this tick */

            /* Heading from job->orientation every tick, so a live edit turns
             * the drift immediately. */
            float rad = (job->orientation + b->angle_offset) * (float)M_PI / 180.0f;
            float nx = b->x + cosf(rad) * step;
            float ny = b->y + sinf(rad) * step;
            /* Wrap (not bounce) so every blob keeps drifting in its own
             * direction. The seam is at width/height, not at the last cell
             * center (width-1): wrapping at width-1 flips a blob sitting
             * between the two (e.g. x=6.5 on a 7-wide grid) to the far edge
             * and back every tick. */
            if (nx < 0.0f) nx += (float)width;
            else if (nx >= (float)width) nx -= (float)width;
            if (ny < 0.0f) ny += (float)height;
            else if (ny >= (float)height) ny -= (float)height;
            b->x = nx;
            b->y = ny;
        }
    }

    /* Every real LED in the grid gets an output entry each tick, lit or
     * not -- see pattern_bouncing_ball's comment on why that's required. */
    int count = 0;
    for (int cell = 0; cell < target_count && count < max_output; cell++) {
        int led = targets[cell];
        if (led < 0) continue; /* gap cell -- nothing wired here */

        int row = cell / width;
        int col = cell % width;

        /* Additive: no blob's peak exceeds its brightness share, so the sum
         * stays within full brightness even if every blob overlaps here. */
        float intensity_sum = 0.0f;
        for (int i = 0; i < blob_count; i++) {
            lava_blob_t *b = &job->lava_blobs[i];
            float dx = (float)col - b->x;
            float dy = (float)row - b->y;
            /* Shortest distance across the wrap seam too, so a blob drifting
             * off one edge fades in across the other instead of popping. */
            if (dx > (float)width * 0.5f) dx -= (float)width;
            else if (dx < -(float)width * 0.5f) dx += (float)width;
            if (dy > (float)height * 0.5f) dy -= (float)height;
            else if (dy < -(float)height * 0.5f) dy += (float)height;
            float dist_sq = dx * dx + dy * dy;
            if (dist_sq > b->radius * b->radius) continue;
            float falloff = smoothstep_falloff(1.0f - (sqrtf(dist_sq) / b->radius));
            intensity_sum += falloff * b->brightness;
        }

        output[count].led_index = led;
        /* _visible_: see the matching comment in pattern_bouncing_ball. */
        rgb_t raw_color = color_interpolate_visible_soft_edge(background, blob_color, intensity_sum, GLOW_EDGE_BAND);
        output[count].color = glow_smooth(led, raw_color);
        count++;
    }
    return count;
}

/* Pattern lookup table */
typedef struct {
    const char *name;
    pattern_fn_t fn;
} pattern_entry_t;

static const pattern_entry_t pattern_table[] = {
    {"solid",        pattern_solid},
    {"blink",        pattern_blink},
    {"pulse",        pattern_pulse},
    {"fade_in",      pattern_fade_in},
    {"breathe",      pattern_breathe},
    {"wave",          pattern_wave},
    {"cylon",         pattern_cylon},
    {"phaser_strip",  pattern_phaser_strip},
    {"rainbow",       pattern_rainbow},
    {"color_wipe",    pattern_color_wipe},
    {"fire",          pattern_fire},
    {"gradient",      pattern_gradient},
    {"warp_pulse",    pattern_warp_pulse},
    {"theater_chase", pattern_theater_chase},
    {"heartbeat",     pattern_heartbeat},
    {"bouncing_ball", pattern_bouncing_ball},
    {"lava",          pattern_lava},
    {"dissolve",      pattern_dissolve},
    {NULL, NULL},
};

pattern_fn_t pattern_get(const char *name)
{
    if (!name) return pattern_solid;

    for (int i = 0; pattern_table[i].name != NULL; i++) {
        if (strcmp(name, pattern_table[i].name) == 0) {
            return pattern_table[i].fn;
        }
    }

    ESP_LOGW(TAG, "Unknown pattern: %s, defaulting to solid", name);
    return pattern_solid;
}

const char **pattern_get_names(int *count)
{
    if (count) *count = pattern_count;
    return pattern_names;
}
