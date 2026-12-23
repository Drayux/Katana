#include "timer.h"

#include <string.h>
#include <pthread.h>

typedef enum {
	TIMER_STATE_INIT = 0,
	TIMER_STATE_READY,
	TIMER_STATE_ACTIVE, // aka "running"
	TIMER_STATE_PAUSE,  // aka "game loading"
	TIMER_STATE_STOP,
	TIMER_STATE_DONE,
} timer_state_t;

typedef struct {
	timer_source_t time_now; /* function pointer: provides 'source time' */
	timedelta_t start_delay;  // start offset (aka 'delay')
	/* ^^ essentially, this is what to use as the initial timer value.
	 * -- positive value => timer starts in the negatives */
} timer_opts_t;

/* Each split entry stores the time at which the corresponding split was
 * completed -- splits are effectively "labeled snapshots" of the timer state
 * - The array is 1-indexed, len is number of splits
 *   ^^ Thus, a run with X splits requires X + 1 timestamps
 *    > (So a run with 3 splits has its final split time is stored at data[3])
 * - Why 1-index splits?
 *   > Easier loop logic for delta calculation
 *   > Most games start at "level 1"
 *   > direct mapping to Lua (which indexes "arrays" at 1) */
typedef struct {
	size_t len;
	split_t _data[];
} timer_splits_t;

typedef struct {
	timer_state_t state;
	timer_opts_t opts;

	size_t split_idx; // current "in progress" split
	timer_splits_t * splits;

	// TODO: Placeholder for the autosplitter context
	// This needs a type, it might move, and I kinda want a name other than
	// autosplitter, splitter, LASR, etc.
	void * autosplitter;

	timestamp_t start_ts; /* raw time source timestamp at run start, excl delay */
	// ^^ TODO: consider long-term (system restart in the middle) runs
	timedelta_t source_offset; /* defines "time zero" reference val */
	/* ^^ (value subtracted from raw time source value) */
	// ^^ TODO: How should the 'zero split' work alongside this?

	timestamp_t pause_ts; /* source time of the latest pause transition */
	pause_type_t pause_reason;
	pause_t pause_delta;
	// ^^ Tiny note: On the weird case game time jumps backwards while paused,
	// the value becomes negative and we effectively start adding time, but
	// this is completely valid. 'Pause' more accurately means: "ignore changes
	// to the source time while in this state"

	// TODO: maybe a category_t here to track the "game" stuff
	// > attempt_count
	// > finished_count
	// > etc.
} timer_ctx_t;

static timer_ctx_t TIMER = { 0 };

/* Timer context locks --
 *
 * timer_lock: Super quick spinlock to grab a time value from the timer context
 * > It should be rare to race here, but we want to guarantee the correct value,
 *   which depends on the timer state and source offset (for the live time val.)
 *   As only the owner thread modifies the timer, it only needs to obtain the
 *   lock when writing. Reading from the main thread is guaranteed valid.
 * splits_lock: This is a rw_lock for the splits context.
 * > This usage pattern offers a conveniently trivial ref counter: Only the
 *   owner thread writes to this pointer, but many threads may wish to be
 *   readers and may simultaneously lock this if they "promise" not to write.
 *
 * Other than grabbing a time from the timer source, the inclusion of
 * timestamps in this state machine allows it to be very block-friendly.
 * To avoid the risk of deadlocks, do not lock both of these at once from the
 * same thread.
 *
 * (Extra note: These live outside the timer context struct because it is
 * meaningfully different if these are initialized but the timer is not.) */
static pthread_spin_lock_t timer_lock = PTHREAD_SPINLOCK_INITIALIZER;
static pthread_rwlock_t splits_lock = PTHREAD_RWLOCK_INITIALIZER;

/* --- */

// General utility
static timer_splits_t * splits_create(size_t count);
static char const * timer_state_to_str(timer_state_t state);

// Touches timer context; caller asserts memory/thread safety
static timestamp_t _timer_get_run_delta_now(void); // absolute run time getter
static timestamp_t _timer_validate_timestamp(timestamp_t transition_ts);
static void _timer_clear(void);
static void _timer_aggregate_pauses(timestamp_t transition_ts);
// static void _timer_export(void);

/* --- Timer exports --- */

timedelta_t timer_get_run_delta_now(timer_comparison_t comparison)
{
	int pause_level = (int) comparison;
	pause_level = (pause_level > (int) __TIMER_PAUSE_MAX) ?
		__TIMER_PAUSE_MAX : pause_level;

	timedelta_t real_time = 0;
	timedelta_t offset_delta = 0;
	pause_t pause = { 0 };
	timer_state_t timer_state;

	pthread_spin_lock(&timer_lock);
	//
	switch ((timer_state = TIMER.state)) {
		default: break; // 0

		case TIMER_STATE_READY:
			offset_delta = TIMER.opts.start_delay;
			break;

		case TIMER_STATE_STOP:
		case TIMER_STATE_DONE:
			memcpy(&pause, &TIMER.pause_delta);
			real_time = TIMER.pause_ts;
			break;

		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
			memcpy(&pause, &TIMER.pause_delta);
			if (pause_level > ((int) TIMER.pause_reason)) {
				/* Include current pause in the load removal calculation */
				real_time = TIMER.pause_delta;
			}
			else {
				/* Pause reason is not valid for this comparison mode */
				real_time = _timer_get_run_delta_now();
			}
			break;
	}
	//
	pthread_spin_unlock(&timer_lock);

	/* Sum load removal times */
	switch (timer_state) {
		default: break;

		/* States where run time is valid */
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
		case TIMER_STATE_STOP:
		case TIMER_STATE_DONE:
			for (int i = 0; i < pause_level; ++i) {
				offset_delta += pause.deltas[i];
			}
			break;
	}
	return (timedelta_t) real_time - offset_delta;
}

timedelta_t timer_get_split_delta_now(split_t * ref, timer_comparison_t comparison)
{
	int pause_level = (int) comparison;
	pause_level = (pause_level > (int) __TIMER_PAUSE_MAX) ?
		__TIMER_PAUSE_MAX : pause_level;

	timedelta_t real_time = 0;
	timer_state_t timer_state;

	if (!ref) {
		return (timedelta_t) 0;
	}

	if (!ref->skipped) {
		// TODO: I may need a switch for subsplits, depending on how I implement them!
		real_time = ref->parent ? ref->parent.time : 0;
	}
	else {
		pthread_spin_lock(&timer_lock);
		//
		switch ((timer_state = TIMER.state)) {
			default: break; // 0

			case TIMER_STATE_STOP:
			case TIMER_STATE_DONE:
				real_time = TIMER.pause_ts;
				break;

			case TIMER_STATE_ACTIVE:
			case TIMER_STATE_PAUSE:
				if (pause_level > ((int) TIMER.pause_reason)) {
					/* Include current pause in the load removal calculation */
					real_time = TIMER.pause_delta;
				}
				else {
					/* Pause reason is not valid for this comparison mode */
					real_time = _timer_get_run_delta_now();
				}
				break;
		}
		//
		pthread_spin_unlock(&timer_lock);
	}

	/* Sum load removal times */
	switch (timer_state) {
		default: break;

		/* States where run time is valid */
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
		case TIMER_STATE_STOP:
		case TIMER_STATE_DONE:
			for (int i = 0; i < pause_level; ++i) {
				offset_delta += pause.deltas[i];
			}
			break;
	}

	/* FOR NEXT TIME: I have this backwards. I need to set real_time to ref->time
	 * if the split is already done, and always resolve the parent. */
	return real_time - offset_delta - (timedelta_t) ref->time;
}

size_t timer_get_split_idx(void)
{
	size_t split_idx;

	pthread_spin_lock(&timer_lock);
	//
	split_idx = TIMER.split_idx;
	//
	pthread_spin_unlock(&timer_lock);

	return split_idx;
}

int timer_get_pause_reason(void)
{
	timer_state_t timer_state;
	pause_type_t pause_reason;

	pthread_spin_lock(&timer_lock);
	//
	timer_state = TIMER.state;
	pause_reason = TIMER.pause_reason;
	//
	pthread_spin_unlock(&timer_lock);

	switch (timer_state) {
		default: break; // TIMER_PAUSE_NONE

		case TIMER_STATE_READY:
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
		case TIMER_STATE_STOP:
			return (int) pause_reason;
	}
	return (int) TIMER_PAUSE_NONE;
}

/* Returns true if the timer is paused.
 * Note that it is defined for this to be true in the stopped and ready states
 * as an effect of allowing a run to start (or resume) from the paused state.
 * (Refer to timer_get_pause_reason) */
bool timer_is_paused(void)
{
	return (timer_get_pause_reason() >= 0);
}

/* Returns true if the timer is in a state where the autosplitter should be
 * scanning memory. Of course, even if the run is active, if no autosplitter
 * is loaded, then this will return false. */
bool timer_is_scanning(void)
{
	timer_state_t timer_state;
	bool auto_splitter_exists;

	pthread_spin_lock(&timer_lock);
	//
	timer_state = TIMER.state;
	auto_splitter_exists = (TIMER.autosplitter != NULL);
	//
	pthread_spin_unlock(&timer_lock);

	switch (timer_state) {
		default: break; // false

		case TIMER_STATE_READY:
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
			return auto_splitter_exists;
	}
	return false;
}

/* Returns true if a run is in progress */
bool timer_is_running(void)
{
	timer_state_t timer_state;

	pthread_spin_lock(&timer_lock);
	//
	timer_state = TIMER.state;
	//
	pthread_spin_unlock(&timer_lock);

	switch (timer_state) {
		default: break; // false

		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
			return true;
	}
	return false;
}


/* --- State machine transitions (main thread ONLY) --- */

/* Initialize the timer (aka load the splits) --
 * returns nonzero if the timer context has been modified */
// TODO: arg is a placeholder for the path once the interface is determined
// TODO: I can't decide how to organize this function...I kinda want all of the
// state machine functions to be a big switch with a single return, but doing
// so makes this function painfully nested
int timer_init(void * arg)
{
	size_t split_count;
	bool is_changed = false;

	switch (TIMER.state) {
		default:
			LOG_WARNF("Timer init ignored: no transition from `%s`",
				TIMER.state);
			break;

		/* --- */

		case TIMER_STATE_INIT:
			// placeholder rough-in for the final loading version
			// if (!arg) {
				// LOG_WARN("Could not init timer: no game specified");
				// return 0;
			// }
			// else {
				// LOG_INFO("Initializing timer with run: %s", arg /* path */);
				// some_status = some_loader_routine(arg);
			// }

			LOG_INFO("Initializing timer");
			// fallthrough
		case TIMER_STATE_DONE:
		case TIMER_STATE_READY:
		case TIMER_STATE_STOP:
			// TODO: Use the interface (that will be) in splits/game/whatever to load
			// the splits file at the given path.
			(void) arg;
			split_count = 5; // TODO: just for testing
			////////

			// pthread_rwlock_wrlock(&timer_lock);
			// -- load the timer options from the spec file
			// pthread_rwlock_unlock(&timer_lock);

			pthread_rwlock_wrlock(&splits_lock);
			//
			/* placeholder rough-in for the final loading version */
			// if (!arg) {
				// LOG_INFO("Resetting timer");
				// manual loop-clear splits
			// }
			// else {
				// LOG_INFO("Loading run: %s", arg /* path */);
				// _timer_clear();
				// some_status = some_loader_routine(arg);
			// }
			_timer_clear();
			TIMER.splits = splits_create(split_count);
			TIMER.autosplitter = NULL; // TODO
			//
			pthread_rwlock_unlock(&splits_lock);

			if (TIMER.splits) {
				TIMER.state = TIMER_STATE_READY;
			}
			/* TODO: assuming that loads a time_now value if defined... */
			// if (!TIMER.time_now) {
				// TIMER.time_now = timestamp_now;
			// }

			is_changed = true;
			break;
	}
	return (int) is_changed; 
}

/* Releases all dynamic resources
 * ^^ This is the public state transition interface */
int timer_clear(void)
{
	LOG_INFO("Clearing timer");
	pthread_rwlock_wrlock(&splits_lock);
	//
	_timer_clear();
	//
	pthread_rwlock_unlock(&splits_lock);
	return 1; // internal state changed
}

/* NOTE: This does not take a timestamp as tracking adjustments has no meaning
 * here. While somewhat troublesome, it is still possible to resume from this
 * state by shifting every timestamp by the difference of time elapsed between
 * stopping and resuming "as though it was never stopped" an offset delta
 * is present on both sides of the equation.
 *
 * Generally, this exists only an intermediate state for run resets. */
int timer_cancel(void)
{
	timestamp_t ts = sysclock_to_timestamp_now();
	bool is_changed = false;

	switch (TIMER.state) {
		default:
			LOG_WARNF("Timer cancel ignored: no transition from `%s`",
				TIMER.state);
			break;

		/* --- */

		case TIMER_STATE_PAUSE:
			_timer_aggregate_pauses(ts);
		case TIMER_STATE_ACTIVE:
			TIMER.pause_ts = ts; // Track the stop_ts in the pause_ts
			TIMER.pause_reason = TIMER_PAUSE_NONE;
			/* ^^ NOTE: To resume the timer paused, timer_pause(reason) must be
			 *    manually called before timer_start() by design. */
			TIMER.state = TIMER_STATE_STOP;

			is_changed = true;
			LOG_INFO("Timer stopped");
			break;
	}
	return (int) is_changed;
}

/* Set a pause reason, aggregate the current pause delta if the run is active */
int timer_pause(timestamp_t ts, pause_type_t reason)
{
	char const * reason_str = "custom";
	bool is_changed = false;

	if ((ts = timer_validate_timestamp(ts)) == TIMESTAMP_MAX) {
		return 0;
	}

	switch (reason) {
		case TIMER_PAUSE_NONE:
			reason_str = "resume";
			break;
		case TIMER_PAUSE_LOAD:
			reason_str = "loading";
			break;
		case TIMER_PAUSE_GAME:
			reason_str = "game pause";
			break;
		case TIMER_PAUSE_USER:
			reason_str = "manual pause";
			break;
		// default: reason_str = "custom";
	}

	switch (TIMER.state) {
		default:
			LOG_WARNF("Timer pause ignored: no transition from `%s`",
				TIMER.state);
			break;

		/* --- */

		case TIMER_STATE_PAUSE:
			if (reason == TIMER.pause_reason) {
				break; // nothing to do
			}

			_timer_aggregate_pauses(ts);
			// fallthrough
		case TIMER_STATE_ACTIVE:
			TIMER.pause_ts = ts;
			TIMER.state = TIMER_STATE_PAUSE;

			LOG_INFOF("Timer paused (%s)", reason_str);
			// fallthrough
		case TIMER_STATE_READY:
		case TIMER_STATE_STOP:
			TIMER.pause_reason = reason;

			is_changed = true;
			break;
	}
	return is_changed;
}

/* A split is essentially a snapshot of the timer context at a given moment.
 * This function always finishes the current split, and then transitions to the
 * split number supplied by the argument.
 *
 * TODO: Considering changing the above -- two parameters, current and next.
 * This function can become a central routine for skip, undo, resplit,
 * sub-split, and so on.
 *
 * ^^ Still figuring out how to handle "undo-ing" a split versus jumping around
 *    for a randomizer or objective subsplit. The former we would want to
 *    retroactively skip any splits in-between. But then how to undo on a split
 *    on a randomizer run? Maybe reference_ts becomes reference_split instead? */
int timer_split(timestamp_t ts, size_t idx)
{
	split_t * ref = NULL;
	char const * split_type_str = "";
	bool is_changed = false;

	/* Validate inputs */
	if (!TIMER.splits) {
		// Cannot split if splits not initialized
		// TODO: Consider a basic "single-split" timer by default
		// ^^ alt: "infinite split" where it keeps appending a new split
		LOG_WARN("Split action ignored: No run loaded!");
		return 0;
	}
	if (idx > TIMER.splits->len) {
		LOG_WARNF("Cannot split to invalid split number: %u", idx);
		return 0;
	}
	if ((ts = timer_validate_timestamp(ts)) == TIMESTAMP_MAX) {
		return 0;
	}

	pthread_rwlock_wrlock(&splits_lock);
	//
	switch (TIMER.state) {
		default:
			LOG_WARNF("Timer split ignored: no transition from `%s`",
				TIMER.state);
			break;

		/* --- */

		case TIMER_STATE_PAUSE:
			_timer_aggregate_pauses(ts);
			// fallthrough
		case TIMER_STATE_ACTIVE:
			if (idx == 0) {
				split_type_str = " [FINISH]";
			}
			else if (idx > TIMER.split_idx + 1) {
				split_type_str = " [JUMP]";
			}
			/* else if (idx == TIMER.split_idx + 1); <-- Normal case */
			else if (idx <= TIMER.split_idx) {
				split_type_str = " [RESPLIT]";
			}
			//
			LOG_INFO("Invoke level %u split @ %lu%s", idx, ts, split_type_str);
			LOG_DEBUGF("\t> current split: %d", TIMER.split_idx);

			/* Store the time data at the current split */
			ref = &(TIMER.splits->_data[TIMER.split_idx]);
			ref->split_ts = ts;
			ref->skipped = false;
			memcpy(&ref->pause, &TIMER.pause_delta, sizeof(pause_t));

			if (idx == 0) {
				/* Run is complete --
				 * (don't update index so the timer UI can still highlight the
				 * final split) */
				TIMER.pause_delta = ts;
				TIMER.state = TIMER_STATE_DONE;
			}
			else {
				TIMER.splits->_data[idx].parent = ref;
				TIMER.split_idx = idx;
			}

			/* OLD undo split logic, holding onto this for reference when I
			 * re-implement that (TODO)
			if (idx < timer_ctx.split_idx) {
				// Splitting backwards, unset all splits between here and the
				// new (earlier) index (inclusive)
				for (int i = idx; i < timer_ctx.split_idx; ++i) {
					ref = &(timer_ctx.splits->_data[i]);
					ref->skipped = true;
				}
			} */

			is_changed = true;
			break;
	}
	//
	pthread_rwlock_unlock(&splits_lock);

	return (int) is_changed;
}

/* Helper function to jump to the next split */
int timer_split_next(timestamp_t ts)
{
	size_t next_split = TIMER.split_idx + 1u;

	/* Validation -- still pass through to consolidate error messages */
	if (!TIMER.splits) {
		return timer_split(TIMESTAMP_MAX, 0);
	}

	if (next_split > TIMER.splits->len) {
		/* Final split! */
		return timer_split(ts, 0);
	}

	return timer_split(ts, next_split);
}

/* Starts the timer at the specified reference timestamp.
 * > Timestamp defines timer "zero" not a scheduled future start time.
 *
 * This functionality also resumes a stopped timer; refer to timer_cancel()
 */
int timer_start(timestamp_t ts)
{
	size_t split_idx;
	split_t * split_ref = NULL;
	timedelta_t restart_delta = 0; // for restoring a stopped timer
	bool is_changed = false;

	switch (TIMER.state) {
		/* TODO: Do I want a transition from TIMER_STATE_PAUSE? */
		// ^^ leaning towards 'no' -- responsibility of this function is to
		//    manipulate the source_offset as necessary
		default:
			LOG_WARNF("Timer start ignored: no transition from `%s`",
				TIMER.state);
			break;

		/* --- */

		case TIMER_STATE_READY:
			// TODO: Check for pause / load condition immediately
			// These auto splitter functions until the timer is running, but
			// some games may start real time from a load screen or cutscene
			// ^^ Current interface in mind is that the autosplitter has a
			// cyclic "paused" function, which returns the pause reason (type)
			// Anytime this changes, it calls timer_pause() to set the reason.

			TIMER.start_ts = ts;
			TIMER.pause_ts = -TIMER.opts.start_delay;
			// ^^ if the run starts in a load, pause timestamp already set
			TIMER.source_offset = (timedelta_t) ts - TIMER.pause_ts;
			/* ^^ NOTE: READY is special because the ts arg will be the raw
			 *    timestamp by nature; all other calls have the offset set */
			TIMER.split_idx = 1;
			TIMER.state = TIMER_STATE_ACTIVE;

			LOG_INFO("Timer started");
			is_changed = true;
			break;
		case TIMER_STATE_STOP:
			/* TODO: I've been split if this function should semantally mean
			 * "Update the timer as though it started at this timestamp" or
			 * simply "resume from this timestamp (relative to the original
			 * offset.)"
			 * For now, I've implemented the latter. If I move to the former,
			 * then the init looks identical to TIMER_STATE_READY (just simply
			 * take function arg `ts` - start_delay) but then the caller must
			 * do the following psuedo-code math. 
				restart_delta = time_now() - TIMER.pause_ts;
				raw_pause_ts = TIMER.pause_ts + TIMER.source_offset;
				raw_start_ts = raw_pause_ts - TIMER.pause_ts === TIMER.source_offset;
				new_start_ts = raw_start_ts + restart_delta;
				^^ time_now + source_offset - pause_ts
				^^ aka cancel out the offset for the raw time, and subtract the
				   current run time: pause_ts to get the new time this run started
			 * NOTE: This would add back in start_delay to the start ts, which
			 * I've currently opted to exclude from this metric.
			 * --- */

			restart_delta = (timedelta_t) ts - TIMER.pause_ts;
			//
			TIMER.start_ts += restart_delta;
			// ^^ TODO: possible underflow
			// -- TIMER.pause_ts already set
			TIMER.source_offset += restart_delta;
			// -- TIMER_split_idx already set
			TIMER.state = TIMER_STATE_ACTIVE;

			LOG_INFOF("Timer restored (delta: %s%ld)",
				(restart_delta < 0) ? "-" : "+",
				restart_delta);
			LOG_DEBUGF("\t> original offset: %ul\n\t> new offset: %lu)",
				TIMER.source_offset - restart_delta,
				TIMER.source_offset); /* raw time === src_offset --> game time === 0 */
			is_changed = true;
			break;
	}
	return (int) is_changed;
}

/* --- Internal context management --- */

static timer_splits_t * splits_create(size_t count)
{
	size_t alloc_count = count + 1u;
	size_t alloc_size = sizeof(timer_splits_t) + (sizeof(split_t) * alloc_count);
	timer_splits_t * ret = malloc(alloc_size);
	ASSERT_ALLOC(ret, NULL);

	memset(ret, 0, alloc_size);
	ret->len = count; // i.e., total alloc len of 4 represents 3 timer splits
	while (alloc_count--) {
		// Reuse the count var to initialize defaults for each split
		ret->_data[alloc_count].skipped = true;
	}
	return ret;
}

static char const * timer_state_to_str(timer_state_t state)
{
	switch (state) {
		case TIMER_STATE_INIT:
			return "NEW";
		case TIMER_STATE_READY:
			return "READY";
		case TIMER_STATE_ACTIVE:
			return "ACTIVE";
		case TIMER_STATE_PAUSE:
			return "PAUSED";
		case TIMER_STATE_STOP:
			return "INACTIVE";
		case TIMER_STATE_DONE:
			return "DONE";
	}
	return "INVALID"; // default
}

static timestamp_t _timer_get_run_delta_now(void)
{
	timestamp_t time_now = TIMESTAMP_MAX;

	if (TIMER.opts.timer_source) {
		/* NOTE / TODO: This would generally be the autosplitter-defined
		 * function. However, this function pointer should point to a wrapper
		 * (wrapper function maintained by the autosplitter component) which
		 * will maintain the thread-safety.
		 *
		 * At the present, I anticipate this will be some form of return a
		 * cached value which is updated at every poll, but it could be
		 * possible to use the lua/run definition to dynamically construct a
		 * pointer map in the C context. */
		time_now = TIMER.opts.timer_source();
	}
	else {
		/* Default timer source is the system monotonic clock */
		time_now = sysclock_to_timestamp_now() - TIMER.source_offset;
	}

	return time_now;
}

/* TODO: This is mostly a stub; the original use case was to run timestamp_now()
 * for 0-timestamps and ensure they weren't before the start time. This no
 * longer applies quite the same with the time source system. */
static timestamp_t _timer_validate_timestamp(timestamp_t transition_ts)
{
	if (transition_ts > (timestamp_t) TIMEDELTA_MAX) {
		LOG_WARN("Timestamp goes back in time");
		// LOG_WARNF("Timestamp goes back in time\n"
			// "\t-- start timestamp: %llu\n"
			// "\t-- split timestamp: %llu",
			// TIMER.start_ts, transition_ts);
		return TIMESTAMP_MAX;
	}
	return transition_ts;
}

static void _timer_clear(void)
{
	NULL_FREE(TIMER.splits);
	memset(&TIMER, 0, sizeof(TIMER));
	TIMER.state = TIMER_STATE_INIT;
}

/* Caller to maintain the pause reason (after invoking this helper) */
static void _timer_aggregate_pauses(timestamp_t transition_ts)
{
	timestamp_t * delta_ref;

	if (TIMER.state == TIMER_STATE_PAUSE) {
		delta_ref = &(TIMER.pause_delta.deltas[TIMER.pause_reason]);
		(*delta_ref) += (transition_ts - TIMER.pause_ts);
		//
		TIMER.pause_ts = ts;
	}
}

/* Called every time the timer context changes to allow thread-safe reads */
/* -- (Marked for removal, change of design.)
static void _timer_export(void)
{
	// SCANNING?
	switch (TIMER.state) {
		default:
			atomic_store(&timer_exports.is_scanning, false);
			break;
		case TIMER_STATE_READY:
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
			atomic_store(&timer_exports.is_scanning,
				TIMER.autosplitter != NULL);
			break;
	}

	// RUNNING?
	switch (TIMER.state) {
		default:
			atomic_store(&timer_exports.is_running, false);
			break;
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
			atomic_store(&timer_exports.is_running, true);
			break;
	}

	// PAUSED?
	switch (TIMER.state) {
		default:
			atomic_store(&timer_exports.pause_reason, TIMER_PAUSE_NONE);
			break;
		case TIMER_STATE_READY:
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
		case TIMER_STATE_STOP:
			atomic_store(&timer_exports.paused_reason, TIMER.pause_reason);
			break;
	}

	timer_exports.base_time; // aka source_offset
	timer_exports.run_time; // aka "now time" if running, pause_ts if paused
}
 */
