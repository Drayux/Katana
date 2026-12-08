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
	timedelta_t start_offset;  // start offset (aka 'delay'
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

/* Unsure where to put this (TODO) -- My revised brainstorm on the start offset
 *
 * The "gotcha" I've realized is that all of the timing, relative or absolute,
 * works because every *other* use case of the timestamp is the finish
 * timestamp. The start timestamp (rather, the computed offset such that the
 * start time value is always 0) has the ability to capture additional time
 * as an effect of computing the timer reference. The splits, meanwhile, are
 * simply "screenshots" of the time relative to this computed start time.
 *
 * In the context of a split, the timestamp *always* means 'this is how much
 * time has elapsed since the last timestamp.' But for the start of a run, it
 * could mean either 'elapsed time since the start of the time source' or
 * 'initial time value assuming the timer started at zero.'
 * (Per, me using the same API, but wanting to leave it intuitive.)
 *
 * In essence, using the timestamp as the base time always works. It will
 * always compute the correct start for a start at zero.
 *
 * The trivial solution is to enforce the game time uses the same rule:
 * essentially, call timer_start(0) and then skew it with start_offset.
 * My concern immediately becomes losing the convenience of "start and forget"
 * where if multiple categories start at different times, it does not require
 * additional start_offset settings for each category. However, using the
 * "default real time" source would need this anyway.
 *
 * I think the ultimate solution is to abstract this in the time_now functions.
 * The more complex of these implemntations is the real time, since it's rare
 * a game would override this.
 *
 * - timer_start(start_ts) will first call time_now(0) to get the adjusted
 *   timestamp for game time 0.
 * - Since the timer has not been started, this has the useful side effect of
 *   returning real_time_now - 0 or the real time.
 * - The start function "real time time source" will set this value minus the
 *   start_offset setting as the source_offset
 * - Subsequent calls to time_now() now yield the adjusted game time
 * --- However!
 * - For the game time time now, it handles its own source offset, so the
 *   internal value is ignored, even though timer_start sets it.
 * - So, RE2R for example, the timer would start with time_now(52.1) and return
 *   52.1, and save this to source_offset, but said time_now function will
 *   continue to return this always.
 */

typedef struct {
	timer_state_t state;
	timer_opts_t opts;

	size_t split_idx; // current "in progress" split
	timer_splits_t * splits;

	timestamp_t start_ts; /* system monotonic time at run start */
	// ^^ TODO: consider long-term (system restart in the middle) runs
	timedelta_t source_offset; /* defines "time zero" reference val */
	// ^^ TODO: How should the 'zero split' work with this?

	timestamp_t pause_ts; /* source time of the latest pause transition */
	timer_pause_t pause_delta;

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

/* >> timer_source_t */
static timestamp_t timer_time_now_default(timestamp_t ref)
{
	if (!ref) {
		ref = timestamp_now();
	}

	if (ref < TIMER.source_offset) {
		LOG_WARNF("Timestamp goes back in time\n"
			"\t-- start timestamp: %llu\n"
			"\t-- split timestamp: %llu",
			TIMER.source_offset, ref);
		return (timestamp_t) 0;
	}
	return ref - TIMER.source_offset;
}

/* ^^ TODO: (FOR NEXT TIME) I'm still not quite cooking....I'm overthinking
 * something to do with the way we actually get a time and feed it through the
 * event loop. I'd thought, this function is what's used by the UI to determine
 * what to display, but then also what to store for each split....it's an odd
 * chicken and egg scenario. I can't call the time_now function with a timestamp
 * because that timestamp needs time_now. Maybe this function is better called
 * rel_to_abs_time()? adjust_timestamp()? ....yeah I think so. The "ideal" use
 * of the timer is that it doesn't need a timer at all, just a series of time-
 * tagged state transitions. 
 * 
 * Okay yeah that might be it, so the time_source is really a responsibility of
 * the autospliter (to be renamed something like "game") component. It should
 * be exposed there for the UI if a manual split is made, and this timer if
 * no timestamp is provided. It just happens that the "default time source"
 * will secretly call back to here to borrow the timer's source_offset value. */

static timer_splits_t * timer_splits_create(size_t count);
static timestamp_t timer_validate_timestamp(timestamp_t transition_ts);
static void timer_aggregate_pauses(timestamp_t transition_ts);
static char const * timer_state_to_str(timer_state_t state);

/* --- State machine transitions --- */

/* NOTE: Some transitions are "optionally" supported (or deliberately not
 * supported) that would otherwise be valid operations to the timer:
 *  - splitting while the timer is stopped
 *  - resetting while the timer is running
 *
 * Generally, this state machine can be quite permissive, and we leave it to
 * the frontend's implemention of various safeties. For example, resetting
 * (loading) from any state is supported, even if we might not *want* to do so
 * during a PB run. Thus, any frontend implementation is intended to first poll
 * the appropriate timer state before firing an arbitrary transition.
 *
 * That said, a haphazard publisher (say a broken IPC client) that keeps firing,
 * say, split commands may exist. In such a case, it is also reasonable that
 * the stop state truly means the timer is stopped, even if this is a
 * "less permissive" operation.
 */

/* Initialize the timer (aka load the splits) --
 * returns nonzero if the timer context has been modified */
// TODO: arg is a placeholder for the path once the interface is determined
int timer_init(void * arg)
{
	size_t split_count;

	switch (TIMER.state) {
		default:
			LOG_WARN("Timer init ignored: no transition from `%s`",
				TIMER.state);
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
	TIMER.splits = timer_splits_create(split_count);
	if (TIMER.splits) {
		TIMER.state = TIMER_STATE_READY;
	}
	/* TODO: assuming that loads a time_now value if defined... */
	// if (!TIMER.time_now) {
		// TIMER.time_now = timestamp_now;
	// }
	//
	pthread_rwlock_unlock(&timer_lock);

	return 1;
}

/* Releases all dynamic resources */
int timer_clear(void)
{
	LOG_INFO("Clearing timer");

	pthread_rwlock_wrlock(&timer_lock);

	NULL_FREE(TIMER.splits);
	//
	memset(&TIMER, 0, sizeof(TIMER));
	TIMER.state = TIMER_STATE_INIT;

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
	switch (TIMER.state) {
		default:
			LOG_WARN("Timer cancel ignored: no transition from `%s`",
				TIMER.state);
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
			TIMER.pause_ts = ts;
			TIMER.state = TIMER_STATE_STOP;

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

// TODO: This is effectivley replaced by timer_time_now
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
