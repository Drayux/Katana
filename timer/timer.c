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

	timedelta_t start_offset;  // start offset (aka 'delay'
	/* ^^ essentially, this is what to use as the initial timer value.
	 * -- positive value => timer starts in the negatives */
	// ^^ TODO: consider moving this to a separate "timer settings" component
	timedelta_t source_offset; // defines source time 'zero' (internal)
	/* ^^ run start (minus start_offset) if relative time source;
	 *   game time (absolute source) left at 0 or source_offset setting
	 *   > TODO: This is a bit of a weird one because it can technically just
	 *     be handled in the game_time() splitter function rather than a setting
	 *     Thus, this (public) interface might become something alike
     *     >>> function(mem_pattern, precision, offset) */

	/* ^^ TODO: How should the 'zero split' work with this? */

	timestamp_t run_ts; /* system monotonic time at run start */
	// ^^ TODO: consider long-term (system restart in the middle) runs

	timer_pause_t pause_delta;
	timestamp_t pause_ts; /* source time of the latest pause transition */

	size_t split_idx; // current split (in progress)
	timer_splits_t * splits;
	timer_source_t time_now; /* function pointer: provides 'source time' */

	// TODO: maybe a category_t here to track the "game" stuff
	// > attempt_count
	// > finished_count
	// > etc.
} timer_ctx_t;

static timer_ctx_t TIMER = { 0 };
static pthread_rwlock_t timer_lock = PTHREAD_RWLOCK_INITIALIZER;

/* ^^ NOTE: About this lock. It is used quite sparingly on the assertion that
 * the timer state is only manipulated by the main thread. Thus, the
 * transitions need only write lock when changing values and external threads
 * requesting copies of the state need only read lock. */

/* --- */

static timer_splits_t * timer_splits_create(size_t count);
static timestamp_t timer_validate_timestamp(timestamp_t transition_ts);
static void timer_aggregate_pauses(timestamp_t transition_ts);
static char const * timer_state_to_str(timer_state_t state);

/* --- State machine transitions --- */

/* NOTE: On the supported transitions.
 *
 * Some transitions are "optionally" supported (or deliberately not supported)
 * that would otherwise be valid operations to the timer. Examples include:
 *  - splitting while the timer is stopped
 *  - resetting while the timer is running
 *
 * My rationale for what should and should not be included is best summarized
 * as "does this transition have meaning?"
 *
 * The challenge is where to draw the line about the roles of the timer.
 * Generally, the state machine can be quite permissive, and we leave it up to
 * the frontend's implemention of various safeties. For example, resetting
 * (loading) from any state is supported, even if we might not *want* to do so
 * during a PB run. Alas, a front end can poll if the timer is running, and
 * prompt the user accordingly.
 *
 * That said, perhaps we have a haphazard IPC integration that keeps trying to
 * split, it is also reasonable that the stop state truly means the timer is
 * stopped, even if this is a "less permissive" operation.
 */

/* Initialize the timer (aka load the splits) --
 * returns nonzero if the timer context has been modified */
// TODO: arg is a placeholder for the path once the interface is determined
int timer_init(void * arg)
{
	size_t split_count;

	switch (timer_ctx.state) {
		default:
			LOG_WARN("Timer init ignored: no transition from `%s`",
				timer_ctx.state);
			return 0;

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
			break;
		case TIMER_STATE_DONE:
		case TIMER_STATE_READY:
		case TIMER_STATE_STOP:
			// placeholder rough-in for the final loading version
			// if (!arg) {
				// LOG_INFO("Resetting timer");
			// }
			// else {
				// LOG_INFO("Loading run: %s", arg /* path */);
				// timer_clear();
				// some_status = some_loader_routine(arg);
			// }
			timer_clear();
			break;
	}

	// TODO: Use the interface (that will be) in splits/game/whatever to load
	// the splits file at the given path.
	(void) arg;
	split_count = 5; // TODO: just for testing
	////////

	pthread_rwlock_wrlock(&timer_lock);
	//
	timer_ctx.splits = timer_splits_create(split_count);
	if (timer_ctx.splits) {
		timer_ctx.state = TIMER_STATE_READY;
	}
	/* TODO: assuming that loads a time_now value if defined... */
	if (!timer_ctx.time_now) {
		timer_ctx.time_now = timestamp_now;
	}
	//
	pthread_rwlock_unlock(&timer_lock);

	return 1;
}

/* Releases all dynamic resources */
int timer_clear(void)
{
	LOG_INFO("Clearing timer");

	pthread_rwlock_wrlock(&timer_lock);

	NULL_FREE(timer_ctx.splits);
	//
	memset(&timer_ctx, 0, sizeof(timer_ctx_t));
	timer_ctx.state = TIMER_STATE_INIT;

	pthread_rwlock_unlock(&timer_lock);
	return 1;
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
	timestamp_t ts = timestamp_now();
	bool is_changed = false;

	pthread_rwlock_wrlock(&timer_lock);
	//
	switch (timer_ctx.state) {
		default:
			LOG_WARN("Timer cancel ignored: no transition from `%s`",
				timer_ctx.state);
			break;

		/* --- */

		case TIMER_STATE_PAUSE:
		case TIMER_STATE_LOAD:
			//
			/* Aggregate pause/load time, if any */
			timer_aggregate_pauses(ts);
			// fallthrough
		case TIMER_STATE_ACTIVE:
			LOG_INFO("Timer stopped");
			timer_ctx.pause_ts = ts;
			timer_ctx.state = TIMER_STATE_STOP;

			is_changed = true;
			break;
	}
	//
	pthread_rwlock_unlock(&timer_lock);
	return (int) is_changed;
}

/* Refer to timer_cancel(), resumes the timer when stopped
 *
 * TODO: Considering tweaking this function's role to shift an entire run as
 * though it started at X timestamp. (For a resume like this, the `ts` param
 * would go from `shift_delta = ts - pause_ts` to `shift_delta = ts - start_ts`
 * Thus, to resume a stop, this would be called with now - (pause_ts - start_ts)
 */
int timer_start(timestamp_t ts)
{
	size_t split_idx;
	split_t * split_ref = NULL;
	timedelta_t restart_delta = 0; // for restoring a stopped timer
	bool is_changed = false;

	pthread_rwlock_wrlock(&timer_lock);
	//
	switch (timer_ctx.state) {
		default:
			LOG_WARN("Timer start ignored: no transition from `%s`",
				timer_ctx.state);
			break;

		/* --- */

		case TIMER_STATE_READY:
			LOG_INFO("Timer started");

			// TODO: Check for pause / load condition immediately
			// These auto splitter functions until the timer is running, but
			// some games may start real time from a load screen or cutscene

			timer_ctx.source_offset = (timedelta_t) ts - timer_ctx.start_offset;
			// ^^ TODO: absolute (game) times should ignore the transition timestamp
			timer_ctx.pause_ts = timer_ctx.source_offset; 
			// ^^ if the run starts in a load, pause timestamp already set
			timer_ctx.run_ts = timestamp_now(); /* always system time */
			timer_ctx.split_idx = 1;
			timer_ctx.state = TIMER_STATE_ACTIVE;

			is_changed = true;
			break;
		case TIMER_STATE_STOP:
			LOG_INFO("Restoring stopped timer");
			split_idx = timer_ctx.split_idx;

			delta = (long long) (ts - timer_ctx.pause_ts);
			/* Underflow technicaly OK, the math still works; problems arise if the new
			 * base timestamp is so high that the split timestamps overflow.
			 *
			 * Pretend 4-bit values for this example, and our run is:
			 *  - start: 1
			 *  - sp2: 3
			 *  - sp3: 4
			 * new_ts: 12, old_ts: 1 (unsigned)
			 * 12 - 1 = 11 (-5 signed)
			 *  //
			 *  1 + -5 = -4 -> 12 = 1 + 11
			 *  3 + -5 = -2 -> 14 = 3 + 11
			 *  4 + -5 = -1 -> 15 = 4 + 11
			 *
			 * The other way works too:
			 *  - start: 12
			 *  - sp2: 14
			 *  - sp3: 15
			 * new_ts: 1, old_ts: 12 (unsigned)
			 * 1 - 12 = -11 (but -11 cannot exist in 4 bytes, so it becomes 5)
			 *  //
			 *  12 + 5 = 17 -> 1
			 *  14 + 5 = 19 -> 3
			 *  15 + 5 = 20 -> 4
			 */

			timer_ctx.start_ts += delta;
			for (int i = 1; i < split_idx; ++i) {
				ref = &(timer_ctx.splits->_data[i]);
				ref->split_ts += delta;
			}
			timer_ctx.state = TIMER_STATE_ACTIVE;

			is_changed = true;
			break;
	}
	//
	pthread_rwlock_unlock(&timer_lock);
	return (int) is_changed;
}

timer_state_t timer_split(timestamp_t ts, size_t idx)
{
	split_t * ref = NULL;

	/* Validate inputs */
	if (!timer_ctx.splits) {
		// Cannot split if splits not initialized
		// TODO: Consider a basic "single-split" timer by default
		// ^^ alt: "infinite split" where it keeps appending a new split
		LOG_WARN("Split action ignored: No run loaded!");
		return timer_ctx.state;
	}
	if (idx > timer_ctx.splits->len) {
		LOG_WARNF("Cannot split to invalid split number: %u", idx);
		return timer_ctx.state;
	}
	if (!(ts = timer_validate_timestamp(ts))) {
		return timer_ctx.state;
	}

	LOG_INFOF("curr split: %d; next split %d", timer_ctx.split_idx, idx);

	pthread_rwlock_wrlock(&timer_lock);
	//
	switch (timer_ctx.state) {
		case TIMER_STATE_PAUSE:
		case TIMER_STATE_LOAD:
			/* Aggregate pause/load time, if any */
			timer_aggregate_pauses(ts);
			// fallthrough
		case TIMER_STATE_ACTIVE:
			LOG_INFOF("Timer split %u at %llu", idx, ts);

			timer_ctx.pause_ts = ts;

			if (idx == 0) {
				/* Run is complete */

				// TODO: Not quite sure how I want to use the 0-split here;
				// NOTE THAT SKIPPING THE LAST SPLIT LEAVES US INCOMPLETE RIGHT
				// NOW

				// Store the time data at the previous split
				ref = &(timer_ctx.splits->_data[timer_ctx.split_idx]);
				ref->split_ts = ts;
				ref->load_delta = timer_ctx.load_delta;
				ref->pause_delta = timer_ctx.pause_delta;
				ref->skipped = false;

				// ref = &(timer_ctx.splits->_data[0]);
				// ref->split_ts = ts;
				// ref->load_delta = timer_ctx.load_delta;
				// ref->pause_delta = timer_ctx.pause_delta;

				timer_ctx.state = TIMER_STATE_DONE;
			}
			else if (idx > timer_ctx.split_idx) {
				/* Normal case, we're advancing our split */

				// Store the time data at the previous split
				ref = &(timer_ctx.splits->_data[timer_ctx.split_idx]);
				ref->split_ts = ts;
				ref->load_delta = timer_ctx.load_delta;
				ref->pause_delta = timer_ctx.pause_delta;
				ref->skipped = false;
			}
			else if (idx < timer_ctx.split_idx) {
				/* Splitting backwards, unset all splits between here and the
				 * new (earlier) index (inclusive) */
				for (int i = idx; i < timer_ctx.split_idx; ++i) {
					ref = &(timer_ctx.splits->_data[i]);
					ref->skipped = true;
				}
			}
			else {
				LOG_DEBUG("Timer transition: `split` ignored");
			}
			//
			timer_ctx.split_idx = idx;
			break;

		default:
			LOG_DEBUG("Timer transition: `split` ignored");
	}
	//
	pthread_rwlock_unlock(&timer_lock);

	return timer_ctx.state;
}

// Helper function to jump to the next split
timer_state_t timer_split_next(timestamp_t ts)
{
	size_t next_split = timer_ctx.split_idx + 1u;

	/* Validation -- still pass through to consolidate error messages */
	if (!timer_ctx.splits) {
		return timer_split(0, 0);
	}

	if (next_split > timer_ctx.splits->len) {
		/* Final split! */
		return timer_split(ts, 0);
	}

	return timer_split(ts, next_split);
}

timer_state_t timer_pause_game(timestamp_t ts)
{
	if (!(ts = timer_validate_timestamp(ts))) {
		return timer_ctx.state;
	}

	pthread_rwlock_wrlock(&timer_lock);
	//
	switch (timer_ctx.state) {
		case TIMER_STATE_LOAD:
			/* Aggregate pause/load time, if any */
			timer_aggregate_pauses(ts);
			// fallthrough
		case TIMER_STATE_ACTIVE:
			LOG_INFO("Timer paused (game paused)");
			timer_ctx.pause_ts = ts;
			timer_ctx.state = TIMER_STATE_PAUSE;
			break;

		case TIMER_STATE_PAUSE:
			/* Nothing to do if already paused */
		default:
			LOG_DEBUG("Timer transition: `pause` ignored");
	}
	//
	pthread_rwlock_unlock(&timer_lock);

	return timer_ctx.state;
}

timer_state_t timer_pause_load(timestamp_t ts)
{
	if (!(ts = timer_validate_timestamp(ts))) {
		return timer_ctx.state;
	}

	pthread_rwlock_wrlock(&timer_lock);
	//
	switch (timer_ctx.state) {
		case TIMER_STATE_PAUSE:
			/* Aggregate pause/load time, if any */
			timer_aggregate_pauses(ts);
			// fallthrough
		case TIMER_STATE_ACTIVE:
			LOG_INFO("Timer paused (loading)");
			timer_ctx.pause_ts = ts;
			timer_ctx.state = TIMER_STATE_LOAD;
			break;

		case TIMER_STATE_LOAD:
			/* Nothing to do if already loading */
		default:
			LOG_DEBUG("Timer transition: `load` ignored");
	}
	//
	pthread_rwlock_unlock(&timer_lock);

	return timer_ctx.state;
}


/* --- State aggregator helpers --- */

// would be a static inline except that we need the global context
char const * timer_get_state_str(void)
{
	char const * state_str = "UNKNOWN";

	pthread_rwlock_rdlock(&timer_lock);
	switch (timer_ctx.state) {
		case TIMER_STATE_INIT:
			state_str = "NEW";
			break;
		case TIMER_STATE_READY:
			state_str = "READY";
			break;
		case TIMER_STATE_ACTIVE:
			state_str = "ACTIVE";
			break;
		case TIMER_STATE_PAUSE:
			state_str = "PAUSED (game pause)";
			break;
		case TIMER_STATE_LOAD:
			state_str = "PAUSED (game load)";
			break;
		case TIMER_STATE_STOP:
			state_str = "STOPPED";
			break;
		case TIMER_STATE_DONE:
			state_str = "RUN FINISHED";
			break;
	}
	pthread_rwlock_unlock(&timer_lock);

	return state_str;
}

timestamp_t timer_get_time_now(timer_comparison_t comparison)
{
	timestamp_t timer_time = (timestamp_t) 0u; 
	timestamp_t removed_total = (timestamp_t) 0u; 

	timestamp_t compare_time;

	pthread_rwlock_rdlock(&timer_lock);
	//
	switch(timer_ctx.state) {
		case TIMER_STATE_INIT:
		case TIMER_STATE_READY:
			pthread_rwlock_unlock(&timer_lock);
			return (timestamp_t) 0u; // default

		/* --- */

		case TIMER_STATE_STOP:
		case TIMER_STATE_DONE:
			compare_time = timer_ctx.pause_ts;
			break;

		case TIMER_STATE_ACTIVE:
			compare_time = timestamp_now();
			break;

		case TIMER_STATE_PAUSE:
			if (comparison < TIMER_COMP_GAME) {
				compare_time = timestamp_now();
			}
			else {
				compare_time = timer_ctx.pause_ts;
			}
			break;
		case TIMER_STATE_LOAD:
			if (comparison < TIMER_COMP_LOAD) {
				compare_time = timestamp_now();
			}
			else {
				compare_time = timer_ctx.pause_ts;
			}
			break;
	}
	switch (comparison) {
		case TIMER_COMP_GAME:
			removed_total += timer_ctx.pause_delta;
			// fallthrough
		case TIMER_COMP_LOAD:
			removed_total += timer_ctx.load_delta;
			// falthrough
		default:
			break;
	}
	timer_time = compare_time - removed_total - timer_ctx.start_ts;
	//
	pthread_rwlock_unlock(&timer_lock);

	return timer_time;
}
/* ^^ TODO: add comparison logic */
timestamp_t timer_get_split_time_now(void)
{
	timestamp_t now_ts = timestamp_now();
	timestamp_t split_ts = (timestamp_t) 0u;

	size_t split_idx;
	split_t * ref = NULL;

	pthread_rwlock_rdlock(&timer_lock);
	//
	if (!timer_ctx.splits) {
		pthread_rwlock_unlock(&timer_lock);
		return 0;
	}

	split_idx = timer_ctx.split_idx;
	if (split_idx == 0) {
		/* Final split, jump to the end of the list */
		split_idx = timer_ctx.splits->len + 1;
	}

	while (split_idx) {
		ref = &(timer_ctx.splits->_data[split_idx - 1]);
		if (!ref->skipped) {
			split_ts = ref->split_ts;
			break;
		}

		--split_idx;
	}

	split_ts = split_ts ? split_ts : timer_ctx.start_ts;
	//
	pthread_rwlock_unlock(&timer_lock);

	return now_ts - split_ts;
}

size_t timer_get_split_idx(void)
{
	size_t split_idx;

	pthread_rwlock_rdlock(&timer_lock);
	//
	split_idx = timer_ctx.split_idx;
	//
	pthread_rwlock_unlock(&timer_lock);

	return split_idx;
}

/* Returns true if a run is in progress -- Intended use case is a safety net to
 * not lose current splits if reload or quit is sent by mistake during a run. */
bool timer_is_running(void)
{
	bool is_running = false; // default

	pthread_rwlock_rdlock(&timer_lock);
	switch(timer_ctx.state) {
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
		case TIMER_STATE_LOAD:
			is_running = true;
			break;

		case TIMER_STATE_INIT:
		case TIMER_STATE_READY:
		case TIMER_STATE_STOP:
			is_running = false;
			break;

		/* TODO: For the DONE case, we might want to save new bests before
		 * quitting. That is....if I do the same implementation as live/libre-
		 * split. (Not sure if I want to or not, yet, but the run history
		 * concept has me inspired to explore alternatives.) */
		case TIMER_STATE_DONE:
			is_running = false;
			break;
	}
	pthread_rwlock_unlock(&timer_lock);

	return is_running;
}

/* Returns true if the timer is in a state where the autosplitter should be
 * scanning memory. Of course, even if the run is active, if no autosplitter
 * is loaded, then this will return false.
 *
 * ^^ TODO: That said, alike is_running, that last notion may be irrelevant
 * depending on my chosen implementation. Since runs will be defined by their
 * lua files, there may never exist a time where a run is loaded but a splitter
 * is not. However, it is still well-defined that runs omit any splitting logic,
 * but that much can be handled by the presence (or lackthereof) of auto
 * splitter functions in the game def.
 * */
bool timer_is_scanning(void)
{
	bool is_scanning = false; // default

	pthread_rwlock_rdlock(&timer_lock);
	switch(timer_ctx.state) {
		case TIMER_STATE_READY:
		case TIMER_STATE_ACTIVE:
		case TIMER_STATE_PAUSE:
		case TIMER_STATE_LOAD:
			is_scanning = true;
			break;

		case TIMER_STATE_INIT:
		case TIMER_STATE_STOP:
		case TIMER_STATE_DONE:
			is_scanning = false;
			break;
	}
	pthread_rwlock_unlock(&timer_lock);

	return is_scanning;
}


/* --- Internal context management --- */

static timer_splits_t * timer_splits_create(size_t count)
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

static timestamp_t timer_validate_timestamp(timestamp_t transition_ts)
{
	if (!transition_ts) {
		// Timestamp param set to 0 used for "split now"
		return timestamp_now();
	}

	if (transition_ts < timer_ctx.start_ts) {
		LOG_WARNF("Timestamp goes back in time\n"
			"\t-- start timestamp: %llu\n"
			"\t-- split timestamp: %llu",
			timer_ctx.start_ts, transition_ts);
		return 0;
	}
	return transition_ts;
}

static void timer_aggregate_pauses(timestamp_t transition_ts)
{
	if (timer_ctx.state == TIMER_STATE_PAUSE) {
		timer_ctx.pause_delta += (transition_ts - timer_ctx.pause_ts);
	}
	else if (timer_ctx.state == TIMER_STATE_LOAD) {
		timer_ctx.load_delta += (transition_ts - timer_ctx.pause_ts);
	}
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
