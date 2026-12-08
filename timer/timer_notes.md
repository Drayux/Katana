### My revised brainstorm on the start offset

The "gotcha" I've realized is that all of the timing, relative or absolute,
works because every *other* use case of the timestamp is the finish
timestamp. The start timestamp (rather, the computed offset such that the
start time value is always 0) has the ability to capture additional time
as an effect of computing the timer reference. The splits, meanwhile, are
simply "screenshots" of the time relative to this computed start time.

In the context of a split, the timestamp *always* means 'this is how much
time has elapsed since the last timestamp.' But for the start of a run, it
could mean either 'elapsed time since the start of the time source' or
'initial time value assuming the timer started at zero.'
(Per, me using the same API, but wanting to leave it intuitive.)

In essence, using the timestamp as the base time always works. It will
always compute the correct start for a start at zero.

The trivial solution is to enforce the game time uses the same rule:
essentially, call timer_start(0) and then skew it with start_offset.
My concern immediately becomes losing the convenience of "start and forget"
where if multiple categories start at different times, it does not require
additional start_offset settings for each category. However, using the
"default real time" source would need this anyway.

I think the ultimate solution is to abstract this in the time_now functions.
The more complex of these implemntations is the real time, since it's rare
a game would override this.

- timer_start(start_ts) will first call time_now(0) to get the adjusted
  timestamp for game time 0.
- Since the timer has not been started, this has the useful side effect of
  returning real_time_now - 0 or the real time.
- The start function "real time time source" will set this value minus the
  start_offset setting as the source_offset
- Subsequent calls to time_now() now yield the adjusted game time

-- However!

- For the game time time now, it handles its own source offset, so the
  internal value is ignored, even though timer_start sets it.
- So, RE2R for example, the timer would start with time_now(52.1) and return
  52.1, and save this to source_offset, but said time_now function will
  continue to return this always.

---

### State Machine Transitions

NOTE: Some transitions are "optionally" supported (or deliberately not
supported) that would otherwise be valid operations to the timer:
 - splitting while the timer is stopped
 - resetting while the timer is running

Generally, this state machine can be quite permissive, and we leave it to
the frontend's implemention of various safeties. For example, resetting
(loading) from any state is supported, even if we might not *want* to do so
during a PB run. Thus, any frontend implementation is intended to first poll
the appropriate timer state before firing an arbitrary transition.

That said, a haphazard publisher (say a broken IPC client) that keeps firing,
say, split commands may exist. In such a case, it is also reasonable that
the stop state truly means the timer is stopped, even if this is a
"less permissive" operation.

---

### TODO LIST

_(Removed overthinking rambling, the conclusion follows.)_

Okay yeah that might be it, so the time_source is really a responsibility of
the autospliter (to be renamed something like "game") component. It should
be exposed there for the UI if a manual split is made, and this timer if
no timestamp is provided. It just happens that the "default time source"
will secretly call back to here to borrow the timer's source_offset value.

```c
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
```

---

### Time source

This relates to the above, a refined visual to define the flow necessary.

Ultimately, the current time is relatively trivial to compute. There are two flows:
- We have an absolute time source (i.e., game time)
- We are using relative time

The timer state itself doesn't really need to consider this, much. It only
operates on timestamps. I've opted to support calling the timer_source function
interally on the chance a timestamp was not provided, but this is not a required
feature.

Where the challenge arises is letting external sources (i.e., the UI) know the
final current time -- what to actually display to the user.

With a static timestamp, all it needs is a call to the system clock and the
timer start time and we're good! Unless...the timer is paused, stopped, etc.
With game time, the UI has no way to compute the time by itself. Thus, either
flow would require a call to some common stateful point to get a meaningful
value. While the autosplitter is responsible for the time source, be it real
time or game time, the timer handles the context which maintains the offset.

Thus, the timer will house the common interfaces:
> timer_source_fp() --> timestamp_t
> calc_absolute_time(timestamp_t) --> timedelta_t

The first of these functions is set when loading a run/autosplitter file. The
timer context is initialized with the timing source. Usually this is real time
(using the default function in timer_common) but this can be the lua_source
function which polls the lua state and reads memory to get a time.
^^ _TODO: Not sure how to handle thread safety with this just yet. It's tempting
to call in directly get the most accurate time, but that extra precision might
be meaningless if the split checks haven't ran._

The second function takes any arbitrary timestamp (so, from the feature example
of the UI, the timestamp it *just* got out of `timer_source_fp`) and crosses
this with the timer context to get a "final, relative to run start" time value.

#### Time source math brainstorming

Underflow technicaly OK, the math still works; problems arise if the new
base timestamp is so high that the split timestamps overflow.

Pretend 4-bit values for this example, and our run is:
 - start: 1
 - sp2: 3
 - sp3: 4
new_ts: 12, old_ts: 1 (unsigned)
12 - 1 = 11 (-5 signed)
 //
 1 + -5 = -4 -> 12 = 1 + 11
 3 + -5 = -2 -> 14 = 3 + 11
 4 + -5 = -1 -> 15 = 4 + 11

The other way works too:
 - start: 12
 - sp2: 14
 - sp3: 15
new_ts: 1, old_ts: 12 (unsigned)
1 - 12 = -11 (but -11 cannot exist in 4 bytes, so it becomes 5)
 //
 12 + 5 = 17 -> 1
 14 + 5 = 19 -> 3
 15 + 5 = 20 -> 4

---

### Mulithreading

Changes to the timer state only ever happen in one thread. However, the values
are referenced in many. Of particular interest: the splits array. At the end
of the day, the important values of a run are the splits array.

This array contains values of which all struct members are needed by external
functions. Thus, even a "summarize and copy" approach will simply resolve to
copying the array, requiring a block likely to be longer than just referencing
the values directly as necessary.

I'm convinced that the best solution for this much is thus the R/W mutex.

**TODO:** What I'm less sure about, is how to handle the timer context.
At first, it seems trivial to not worry about locking these since they're
internal and single-threaded. But a derivable version of the state must be
accessible to other threads. Notably "is the timer running" and the absolute
time calculation.

For the most part, I think these can just be atomics, even if the timer was
just paused so we don't want to advance the rendered time, the same timestamp
is still active, so it makes no difference.

The `timer_source_fp` is troublesome. Beyond the implications of calling a
function whose pointer is still being written, there is a more apparent
challenge of the function itself. The trivial clock is thread safe, but the lua
clock is not. Locking the entire lua state every pass on the chance the time
is needed seems excessive, but so does collecting the time every pass, even if
no timer action happens. Also, collect and copy kills a bit of per-frame
precision for the sake of the UI.
