#ifndef EFFECTS_H
#define EFFECTS_H

#include "lighting.h"
#include "cJSON.h"

/**
 * Resolve an effect definition (from effects dict) into an active job.
 * filters_dict is the current model's top-level "filters" dict, needed to
 * resolve the effect's "filters" array -- each entry there is a *name*
 * referencing an entry in filters_dict, not an inline filter definition.
 */
void effect_resolve(const cJSON *effect_def, const cJSON *filters_dict, active_job_t *job);

/**
 * Resolve a target spec into job->target_indices as a grid (row-major, -1
 * for a gap cell) and set job->grid_width/grid_height. A single "named:X"
 * whose range has a 2D layout uses that layout; any other spec becomes a
 * 1-row grid in the spec's own order. Leaves target_count 0 if nothing
 * resolves.
 */
void effect_resolve_target(const char *target_spec, active_job_t *job);

/**
 * Resolve an inline job entry (from scene definition) into an active job.
 */
void effect_resolve_inline(const cJSON *job_def, const cJSON *filters_dict, active_job_t *job);

#endif /* EFFECTS_H */
