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

// FOR NEXT TIME -- Things left to do.
// - DONE -- Consolidating the the PAUSE / LOAD states to just pause and a
//   "pause reason" (int ^^ )
// - ^^ No "resume from pause" state transition yet lmao
// - DONE -- Thinking about changing the split times to be relative to run start
//   (instead of absolute)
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
// - Consider removing the 0 --> timestamp_now() conversion
//   > There exists ample opportunities to set this value beforehand. By the
//     time it reaches the state machine, I want to assume that it is as-expected.
//     (New "source time" system also allows 0 timestamp!)
// - At some point I need fully decide/refactor signed/unsigned timestamps
//   > Originally unsigned made since when the value was only increasing, now
//     it's just a mess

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

--- 

### Removing multiple levels of load deltas

##### **Trivial example -- only load time or RTA time**
- Assume timer has been paused for some time.
  > The pause timestamp is set, say 3000
  > The run timer (real time) is at maybe 4000 by now
- Also assume that we paused from 1000 - 1500 for the sake of example
  > Pause delta is 500

_Thus, the RTA is 4000 and the LRT is 2500_

2500 <- Pause timestamp - pause delta
  > the "delta in progress" is cancelled by its computed time

##### **A third time complicates this slightly**
- (same setup as before) <-- except the load timer is paused
- Assume the original pause is split at 250/250

RTA: 4000  <- real - "total `<= REAL aka 0` pauses" === 4000 - 0
LRT: 2750  <- pause - "total `<= LOAD` pauses" === 3000 - (250 + 0)
PRT: 2500  <- pause - "total `<= PAUSE` pauses" === 3000 - (250 + 250 + 0)

##### **Alternatively, the pause timer is currently paused**

RTA: 4000  <- real - "no pauses" === 4000 - 0
LRT: 3750  <- real - "total `<= LOAD` pauses" === 4000 - (250 + 0)
PRT: 2500  <- pause - "total `<= PAUSE` pauses" === 3000 - (250 + 250 + 0)

#### Conclusion

Looks like my confusion was when to use the pause timestamp versus the real one.

I was concerned about including the "real time" - "pause timestamp" to
accumulate an additional "pause in progress" if we're using a different metric.
But, any greater pause doesn't care about whatever this value would become.
(Since adding it to the pause timestamp would be cancelled by the lesser pauses
sum, also including the computed "delta in progress.")

Similarly, <= pauses don't need this value because it is never summed in the
first place (as it doesn't 'count' for this level of pause.)
