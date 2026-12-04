#pragma once

#include "common.h"
#include <time.h>

/* All time values are stored as unsigned 64-bit integers in ns. */
// timestamp_t not time_t else we conflict with <time.h>
// ns definitely excessive, but 64 bits gives plenty of head room and gives the
// user more power to customize if they so please.
// (plenty of room means some 540 years)
typedef unsigned long long timestamp_t;
#define TIMESTAMP_MAX ((timestamp_t) -1)

/* Signed version of the timestamp. A "time delta" is considered an adjustment
 * value and thus is assumed to be relatively small, so it is reasonable to
 * drop range. */
typedef long long timedelta_t;
#define TIMEDELTA_MAX ((timedelta_t) TIMESTAMP_MAX >> 1)
#define TIMEDELTA_MIN ((timedelta_t) ~TIMEDELTA_MAX)

/* TODO: This is likely to move before long */
#include <stdbool.h>
#include <stddef.h>
/* --- */

/* Callback to obtain a timestamp representing "right now" */
typedef timestamp_t (* timer_source_t) (void);

/* Tracks an aggregated time delta
 * (i.e. total time if timer started at 0 timestamp) */
// typedef union {
	// timestamp_t delta[2];
	// struct {
		// timestamp_t real;
		// timestamp_t game; /* optional time derived from autosplitter script */
	// };
// } split_delta_t;

// NOTE: (not sure where to put this yet, autosplitter? - TODO) 
// Load time should take precedence. AKA if both are "true" then the load delta
// will be incremented and NOT the pause delta. Generally, this role will be
// the responsibility of the autosplitter / load-remover, only the manual
// reason will be exposed by the UI (or IPC)
typedef enum {
	TIMER_PAUSE_NONE = -1, /* timer running */
	TIMER_PAUSE_LOAD =  0, /* loading screen */
	TIMER_PAUSE_GAME =  1, /* game pause (few runs allow this!) */
	TIMER_PAUSE_USER =  2, /* manual user pause (likely for practice only) */
	__TIMER_PAUSE_MAX,
} timer_pause_mode_t

typedef union {
	timestamp_t delta[(size_t) __TIMER_PAUSE_MAX];
	struct {
		timestamp_t load;
		timestamp_t game;
		timestamp_t user;
		// -- additional modes unnamed
	};
} timer_pause_t;

typedef struct {
	// split_delta_t time;
	timestamp_t time; // aggregated delta time (relative to run start)
	pause_delta_t pause;

	timestamp_t comparison;
	bool skipped; // ignore the following when true (init as true)

	// TODO: This probably needs some form of the following (thinking in terms
	// of what would may appear in a splits.kdl)
	// > type (i.e. main, sub, objective)
	// > tracked_ts
} split_t;


/* TODO (not sure where best to put this note / this may be wildly unnecessary)
 * It would be reasonably possible to allow for any number of "paused" states
 * at the autosplitter writer's discretion, if runners of a game would prefer
 * to track pause time, versus load time, versus cutscene time, versus whatever
 * else. --> Implement the pause aggregates with an array instead of enumerated
 * values. */
typedef enum {
	TIMER_COMP_REAL = 0,
	TIMER_COMP_LOAD, /* Remove time elapsed during loading screens */
	TIMER_COMP_GAME, /* Remove time elapsed during loading AND pause screens */
	TIMER_COMP_USER, /* Remove all time elapsed while the timer was paused */
} timer_comparison_t;

// returns the run-absolute timestamp in nanoseconds (1 seconds = 1 billion ns)
// TODO: We need this function pointer so this probably cannot be an inline
static inline timestamp_t timestamp_now(void)
{
	struct timespec timespec;

	// Monotonic clock is time elapsed since system boot
	// NOTE: Does not tick while system is asleep
	clock_gettime(CLOCK_MONOTONIC, &timespec);

	return timespec.tv_sec * 1000000000ll + timespec.tv_nsec;
}

// returns total number of seconds represented by a given timestamp
// i.e. one minute thirty -> 90
// Truncates ms
static inline time_t timestamp_to_seconds(timestamp_t ts)
{
	// timestamp in nanoseconds; ns === billion === 9 zeros
	return ts / 1000000000ll;
}
