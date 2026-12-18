#pragma once

#include "common.h"
#include "timer_common.h"

bool timer_is_running(void);
bool timer_is_scanning(void);
bool timer_is_paused(void);
int timer_get_pause_reason(void);
timestamp_t timer_get_time_now(timer_comparison_t comparison);
timestamp_t timer_get_split_time_now(void);
size_t timer_get_split_idx(void);

int timer_init(void * arg);
int timer_clear(void);
int timer_cancel(void);
int timer_pause(timestamp_t ts, pause_type_t reason);
int timer_pause_game(timestamp_t ts); // TODO
int timer_pause_load(timestamp_t ts); // TODO
int timer_split(timestamp_t ts, size_t idx);
int timer_split_next(timestamp_t ts);
int timer_start(timestamp_t ts);

/* TODO: As a feature for more casual players, challenge runs, or just practice,
 * being able to resume from a split would be a nice feature to have. (Paired
 * with a save_partial_run() mechanism once I get to the savefiles portion.) */

/* Wrapper functions to call a transition "right now" */
static inline timer_state_t timer_split_next_now(void)
{
	return timer_split_next(0);
}
static inline timer_state_t timer_pause_now(void)
{
	return timer_pause_game(0);
}
static inline timer_state_t timer_load_now(void)
{
	return timer_pause_load(0);
}
