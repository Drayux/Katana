#pragma once

#include "common.h"
#include "timer_common.h"



// FOR NEXT TIME -- Things left to do.
// - Consolidating the the PAUSE / LOAD states to just pause and a "pause reason" (int ^^ )
// - ^^ No "resume from pause" state transition yet lmao
// - Thinking about changing the split times to be relative to run start (instead of absolute)
// - Split to arbitrary index doesn't quite make sense...maybe?
//   > Usually you would skip instead of split if you already missed the end,
//     bumping the timing out into the next split. Right now we save this split
//     and then jump to the arbitrary index, skipping what's in the middle. I 
//     think I like this for autosplitters (think unordered subsplits or randomizers)
//     but it should be well-documented if this is intentional (and I also need
//     a separate "skip" function.)
// - ^^ For either part of this, I probably need to track the "previous split time"
//   with each split so we don't have apparently massive time losses.
//   > (Though, this might be a funny effect for a randomizer run.)
// - A split to the same index can be treated as a time override rather than a no-op
// - Considering a "bonus" split at index 0
//   > Right now, we start a run with the split index set to 1, and its
//     "comparison split" is zeroed-out at index 0. It would be trivially possible
//     to start the run at index 0 (preserving the "don't render any selected
//     split line" rule) and then at our first split event, we jump to split 1
//     and start its time from there. This could be handy for games that start
//     with big cutscenes, but its benefit would depend on the rules of the run.
// - Struggling to track both the "real time" and "source time" in splits. I
//   do not believe an intituive implementation exists while also splitting
//   at a timestamp -- FOR NOW: I'll just track the source time
//   > (Would look like two function parameters or some form of
//     heuristic to compute the real time from the source time, but that's
//     likely to be very flawed.)



timer_state_t timer_init(void * arg);
timer_state_t timer_clear(void);
timer_state_t timer_cancel(void);
timer_state_t timer_start(timestamp_t ts);
timer_state_t timer_split(timestamp_t ts, size_t idx);
timer_state_t timer_split_next(timestamp_t ts);
timer_state_t timer_pause_game(timestamp_t ts); // TODO naming (probably make a parent timer_pause())
timer_state_t timer_pause_load(timestamp_t ts); // ^^

char const * timer_get_state_str(void);
timestamp_t timer_get_time_now(timer_comparison_t comparison);
timestamp_t timer_get_split_time_now(void);
size_t timer_get_split_idx(void);
bool timer_is_running(void);
bool timer_is_scanning(void);

/* TODO: As a feature for more casual players, challenge runs, or just practice,
 * being able to resume from a split would be a nice feature to have. (Paired
 * with a save_partial_run() mechanism once I get to the savefiles portion.) */
// timer_state_t timer_reset_split(void);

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
