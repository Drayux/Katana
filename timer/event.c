/*
 * This is a many to one model. The main thread is the only receiver.
 * When it receives a shutdown signal, it will exit its primary loop and
 * subsequently invoke the shutdown process for its child threads.
 */

#include "event.h"

#include "environment.h"
#include "io_common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/limits.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <unistd.h>

/* -- Event payload heap -- */
#define EVHEAP_LEN 4

typedef struct {
	atomic_bool lock; // prevent two threads from using the same entry
	bool consumed; // true if the event has been handled
	int seqnum; // matches seqnum in the associated event
	size_t len; // payload len in bytes
	size_t size; // allocated space of the buffer (may be greater than len)
	void * buf; // type inferred from event opcode
} event_heap_entry_t; 

static event_heap_entry_t event_heap[EVHEAP_LEN] = { 0 };

static struct {
	int pipe_fd; // listen
	int sock_fd; // listen
	int event_fd; // write
} ctx;

/* --- Static helpers --- */
static event_heap_entry_t * prepare_payload_buffer(void);
static event_t * read_event(int recv_fd); /* message handler for event pipe */
static int _ipcmsg_to_event(io_buf_t * const buf); /* message cb for ipc sock */

/* --- */

/* Initialization protection as it is possible that a publisher thread is fully
 * initialized before the event consumer loop. */
static atomic_bool ready = false;
static pthread_rwlock_t fd_lock = PTHREAD_RWLOCK_INITIALIZER;

static atomic_int ev_counter = 1000; // arbitrary, nonzero makes it easier to spot in logs
// ^^ (unimportant) TODO: No overflow protection implemented yet
static io_buf_t * ev_read_buf = NULL;


/* Send an event via the internal pipe, can be called by any thread.
 * (Thus the event fd is protected with a lock.)
 *
 * Caller to init ALL PUBLIC event_t fields (i.e., no leading _ ) */
int event_send(event_t * ev, void * payload, size_t len)
{
	event_heap_entry_t * heap_ref = NULL;
	int seqnum;
	int bytes_remaining;

	if (!(atomic_load(&ready))) {
		LOG_WARN("drop event: fd not ready");
		return -1;
	}

	/* Prepare the event */
	if (ev->opcode >= __APP_CMD_MAX) {
		// NOTE: I'm a bit iffy where this fits into my personal C coding style
		// It technically breaks the "caller is responsible" rule as an interface
		// function, but it is actively populating the event fields otherwise
		LOG_ERRORF("ignore send event with invalid opcode %d", ev->opcode);
		return -1;
	}

	seqnum = atomic_fetch_add(&ev_counter, 1);
	ev->_seqnum = seqnum;

	if (len && payload) {
		heap_ref = prepare_payload_buffer();
	}
	//
	if (heap_ref) {
		heap_ref->seqnum = seqnum;
		heap_ref->consumed = false;

		if (!heap_ref->buf) {
			LOG_DEBUGF("alloc new event buffer of len %u, index %d",
				len, heap_ref - event_heap);
			errno = 0;
			heap_ref->buf = malloc(len);
			if (errno) {
				LOG_ERROR("alloc event payload buffer fail");
			}
			else {
				heap_ref->size = len;
			}
		}
		else if (len > heap_ref->size) {
			LOG_DEBUGF("realloc event buffer of len %u, index %d",
				len, heap_ref - event_heap);
			errno = 0;
			heap_ref->buf = realloc(heap_ref->buf, len);
			if (errno) {
				LOG_ERROR("realloc event payload buffer fail");
				// could be preserved, but it makes the return value easier
				NULL_FREE(heap_ref->buf);
				heap_ref->buf = NULL;
			}
			else {
				heap_ref->size = len;
			}
		}

		if (heap_ref->buf) {
			memcpy(heap_ref->buf, payload, len);
			ev->_payload = heap_ref - event_heap; // calc array index
		}

		atomic_store(&heap_ref->lock, false);

		/* ^^ At this point, it is possible that an incoming event stomps on
		 * the payload of this event. */
	}
	else {
		ev->_payload = -1;
	}

	pthread_rwlock_rdlock(&fd_lock); // ensure event_fd is valid
	bytes_remaining = io_write_msg(ctx.event_fd, ev, sizeof(event_t),
		true /* try_again */);
	pthread_rwlock_unlock(&fd_lock);
	if (bytes_remaining) {
		LOG_ERRORF("incomplete event write: %s", app_cmd_to_str(ev->opcode));
	}

	return bytes_remaining;
}

int event_send_cmd(app_cmd_t opcode)
{
	event_t crate = { 0 };
	// "prepare the crate for shipment"
	crate.opcode = opcode;
	crate.timestamp = sysclock_to_timestamp_now();
	crate._origin = 0; /* internal event */

	return event_send(&crate, NULL, 0);
}

void * event_ref_payload(event_t * ev)
{
	event_heap_entry_t * heap_ref;

	if (ev->_payload < 0 || ev->_payload >= EVHEAP_LEN) {
		return NULL;
	}

	heap_ref = &event_heap[ev->_payload];

	// spin until released, should be rare
	while (!atomic_exchange(&heap_ref->lock, true));

	if (heap_ref->seqnum != ev->_seqnum) {
		/* Stomped by a more recent event send */
		atomic_store(&heap_ref->lock, false);
		ev->_payload = -1;
		return NULL;
	}
	else if (!heap_ref->buf) {
		/* Shouldn't get here */
		LOG_ERROR("event payload with null buffer");
		heap_ref->consumed = true;
		heap_ref->size = 0;
		atomic_store(&heap_ref->lock, false);
		return NULL;
	}

	return heap_ref->buf;
	// leave the heap entry locked until unref_payload() is called
}

void event_unref_payload(event_t * ev)
{
	event_heap_entry_t * heap_ref;

	if (ev->_payload < 0 || ev->_payload >= EVHEAP_LEN) {
		return;
	}

	heap_ref = &event_heap[ev->_payload];
	heap_ref->consumed = true;
	atomic_store(&heap_ref->lock, false);
}

/* --- */


/* Return value is the command op as an int, 0 if none but OK, negative on
 * failure. Main loop should begin shutdown immediately on the latter.
 * Former two can have any number of stages defined by the app itself (aka the
 * confirm save / confirm reload type of logic is not handled here.
 * This only provides the raw command.) */
int event_poll(event_t * ev_out)
{
	event_t * ev_ref = NULL;
	int status = 0;
	int ready;

	struct pollfd fds[] = {
		// { .fd = ctx.notify_fd, .events = POLLIN },
		{
			.fd = ctx.pipe_fd,
			.events = POLLIN
		},
		{
			.fd = ctx.sock_fd,
			.events = POLLIN
		},
	};
	int const num_fds = (ctx.sock_fd > STDERR_FILENO) ? 2 : 1;

	/* Waits for something to read */
	// TODO consider using ppoll here to support a high refresh rate
	// autosplitter setting
	while (true) {
		ready = poll(fds, num_fds, -1);
		if (ready < 0) {
			if (errno != EINTR) {
				status = -errno;
				LOG_FATAL("unexpected poll error in main event loop");
				return status; // TODO new return value format
			}
			continue;
		}
		else if (fds[1].revents & (POLLERR | POLLHUP)) {
			LOG_WARN("poll error on IPC socket: closing");
			// pthread_rwlock_wrlock(&fd_lock); // NOTE: Currently not needed
			//                                     only accessed by polling thread
			DESTROY_FD(ctx.sock_fd);
			ipc_unlink_socket_path();
			//
			// pthread_rwlock_unlock(&fd_lock);
			continue;
		}
		break;
	}

	// TODO: On the case an internal and ipc event both arrive simultaneously,
	// I cannot yet assert what the best behavior would be. For now, every
	// event will be processed, but it may be prudent to drop those of
	// lower-priority.

	/* IPC SOCK */
	/* Spawns a handler thread for the duration of the connection --
	 * Valid events will be forwarded to the event pipe; some IPC functions
	 * submit no events (for example, a "get_timer_state" request.) */
	if (fds[1].revents) {
		if (fds[1].revents & POLLIN) {
			ipc_handle(fds[1].fd, _ipcmsg_to_event);
			return (int) APP_CMD_ACCEPT; // 129
		}
		else {
			// I don't expect to get here, but it seemed prudent to track
			// so that I might correct it later if I do (TODO)
			LOG_ERRORF("unhandled IPC revent: %u", fds[1].revents);
			DESTROY_FD(ctx.sock_fd);
			ipc_unlink_socket_path();
			return (int) APP_CMD_ERROR; // -1
		}
	}
	/* EV PIPE */
	if (fds[0].revents) {
		if (fds[0].revents & POLLIN) {
			ev_ref = read_event(fds[0].fd);
		}
		else {
			LOG_FATAL("broken event pipe");
			DESTROY_FD(ctx.pipe_fd);

			pthread_rwlock_wrlock(&fd_lock);
			//
			DESTROY_FD(ctx.event_fd);
			//
			pthread_rwlock_unlock(&fd_lock);
			return (int) APP_CMD_ERROR; // -1
		}
	}
	/* TIMEOUT */
	// else {  }

	if (ev_ref) {
		memcpy(ev_out, ev_ref, sizeof(event_t));
	}
	else {
		ev_out->timestamp = timestamp_now();
		ev_out->opcode = APP_CMD_SCAN;
		ev_out->_seqnum = -1;
		ev_out->_payload = -1;
	}
	return (int) ev_ref->opcode;
}

/* caller asserts logline is a buffer of size LOG_LINE_LEN */
int event_get_logline(char * logline_out, event_t const * ev)
{
	char payload_idx_logline[8] = { 0 };
	int len;

	if (ev->_payload > 0) {
		sprintf(payload_idx_logline, ":%hd", ev->_payload);
	}

	memset(logline_out, 0, LOG_LINE_LEN);
	len = snprintf(logline_out, LOG_LINE_LEN - 1,
		">> %s [%d%s] (from %s)",
		app_cmd_to_str(ev->opcode),
		ev->_seqnum,
		payload_idx_logline,
		ev->_origin ? "IPC" : "internal");
	// ^^ This could be faster with sprintf, but snprintf removes any need for
	// upkeep if we change LOG_LINE_LEN down the road

	return (int) len >= LOG_LINE_LEN;
}

/* Prepare event handler loop --
 * Returns 0 on success, -errno on failure
 *
 * NOTE: Event needs no mutex because it is intended to be released in main
 * after the slave threads are joined */
int event_init(void)
{
    int pipe_fds[2];
	int ipc_server_fd;

	/*
	 * TODO: This was originally an "emergency thread wake"
	 * I don't currently have a use for it, but I wanted to hold onto it until
	 * I assert that I don't need it.
	 *
	notify_fd = eventfd(0, O_NONBLOCK | O_CLOEXEC);
    if (notify_fd < 0) {
		LOG_ERROR("eventfd fail: could not create UI thread wake event fd");
		return NULL;
	}
	 */

    if (pipe2(pipe_fds, O_NONBLOCK | O_CLOEXEC) == 0) {
		ctx.pipe_fd = pipe_fds[0];
		ctx.event_fd = pipe_fds[1];
	}
	else {
		LOG_FATAL("pipe failed: could not create app event handler");
		return -errno; // TODO: New error format
	}

	ipc_server_fd = ipc_listen();
	if (ipc_server_fd > STDERR_FILENO) {
		ctx.sock_fd = ipc_server_fd;
	}
	else {
		LOG_WARN("Failed to create IPC listener, running in standalone mode");
		return 1; // non-fatal error (also TODO new error format)
	}

	atomic_store(&ready, true);

	return 0;
}

void event_shutdown(void)
{
	// SET_EVENT(notify_fd);

	pthread_rwlock_wrlock(&fd_lock);
	//
	DESTROY_FD(ctx.event_fd); // event pipe write end
	//
	pthread_rwlock_unlock(&fd_lock);

	/* NOTE: Currently only the polling thread references or knows about these
	 * FDs. Thus, the lock isn't necessary for these. */
	DESTROY_FD(ctx.pipe_fd); // event pipe read end
	DESTROY_FD(ctx.sock_fd);
	ipc_unlink_socket_path();

	for (int idx = 0; idx < EVHEAP_LEN; ++idx) {
		NULL_FREE(event_heap[idx].buf);
	}
}

/* -- INTERNAL -- */

/* Prepare a buffer in the event payload heap for the event we are about to
 * send.
 *
 * NOTE: This function "can" be blocking in extreme cases. This is intentional
 * as somewhat of a built in rate limit. Of course, if it is regularly
 * blocking, then this is a sign of a much greater issue. Alas, we have few
 * event payload slots because both simultaneous and events with payloads are
 * rare. This function will spin on the shared buffer array """the heap"""
 * until it finds a suitable spot.
 *
 * Conditions for such a spot are:
 * - buffer is not locked but consumed (happy case!)
 * - buffer is neither locked nor consumed, buffer seqnum is EVHEAP_LEN fewer
 *   than the incoming seqnum (assumed the event was dropped in this case)
 * (Buffer locked means we don't touch it.)
 *
 * This is also how the atomic boolean works in place of a mutex. Since we
 * continue on a failed atomic_exchange, this is an active spin instead of sleep.
 *
 * TODO: This entire logic works suspiciously well on first build. It certainly
 * needs a lot more testing than I care to give it right now!! Mostly the race
 * condition logic!
 */
static event_heap_entry_t * prepare_payload_buffer(void)
{
	event_heap_entry_t * ref;
	event_heap_entry_t * lsn_ref = NULL; // lowest sequence number

	bool locked;

	/* Loop forever until we set an lsn_ref or the loop breaks from inside
	 * AKA if all entries are locked out, we'll loop until one opens up, else
	 * we'll break as soon as we see an open entry, or fall back to the oldest
	 * unconsumed entry (that was unlocked.) */
	for (int idx = 0; idx < EVHEAP_LEN || lsn_ref == NULL; ref = NULL) {
		if (idx >= EVHEAP_LEN) {
			if (idx == EVHEAP_LEN) {
				/* Loop is now spinning until a buffer is unlocked, warn once */
				LOG_DEBUG("evheap full: all entries locked");
			}
			sched_yield();
			//
			// TODO: For now, we'll give up after awhile
			if (idx > 1000) {
				return NULL;
			}
		}

		ref = &event_heap[(idx++) % EVHEAP_LEN];
		//
		locked = atomic_exchange(&ref->lock, true);
		if (locked) {
			// LOG_DEBUGF("skip locked evheap entry %d", ref - event_heap);
			continue;
		}

		/* Track the oldest event if we need it --
		 * We'll hold the lock on the oldest one we find so it doesn't get
		 * taken by another thread. */
		if (!lsn_ref) {
			lsn_ref = ref;
		}
		else if (ref->seqnum < lsn_ref->seqnum) {
			atomic_store(&lsn_ref->lock, false);
			lsn_ref = ref;
		}

		if (ref->buf && !ref->consumed) {
			/* unconsumed event, skip on the first pass
			 * (ref will become NULL if continue stops the loop) */
			if (ref != lsn_ref) {
				atomic_store(&ref->lock, false);
			}
			continue;
		}

		/* Found an empty candidate! Release the LSN entry we hoarded */
		atomic_store(&lsn_ref->lock, false);
		break;
	}

	/* Precautionary debug logging -- might become unnecessary once the code
	 * is properly tested */
	if (!ref) {
		LOG_DEBUGF("evheap full: use oldest unconsumed payload %d [%d]",
			lsn_ref->seqnum, lsn_ref - event_heap);
	}
	/* --- */

	/* Fallback to use the oldest unconsumed event */
	return ref ? ref : lsn_ref;
}

static event_t * read_event(int recv_fd)
{
	static event_t new_ev;

	int len; // len because we have no on_message CB to io_read()

	/* Reuse a single global buffer to save some load on the heap */
	if (!ev_read_buf) {
		if (!(ev_read_buf = io_buf_create(sizeof(event_t)))) {
			return NULL;
		}
	}

	/* Prefer io_read as pipe writes are atomic under PIPE_LEN bytes */
	len = io_read(recv_fd, ev_read_buf, NULL, NULL);
	if (len < 0) {
		// error logged by internal func
		return NULL;
		// ^^ TODO: Maybe return error via the event itself?
	}

	if (len < sizeof(event_t)) {
		LOG_ERRORF("drop partial app event: " \
			"%ld bytes read does not match %ld expected",
			len, sizeof(event_t));
		return NULL;
	}
	else if (len > sizeof(event_t)) {
		LOG_ERROR("received event larger than expected");
		// keep going
	}

	memcpy(&new_ev, ev_read_buf->_buf, sizeof(event_t));
	ev_read_buf->filled = 0;

	// TODO: This value has a dubiously limited lifetime (currently static)
	// (Compatible with my current implementation, but it could cause trouble
	// if I forget this and change how I use this later on.)
	return &new_ev;
}

/* IPC message -> timer event parser
 *
 * >> io_handler_t function signature <<
 * This function is ran on an io_buffer any time it receives data. Depending on
 * the transmission from the IPC client, if it sends messages in parts, this
 * function could be ran multiple times, each time with more data until a
 * complete message is seen (reported length matches received length.)
 *
 * This function also handles non-event IPC messages (status inquiries) as a
 * side effect of being responsible for determining when a complete message has
 * been received. It does this by wiping the IO buffer and populating it with
 * a reply payload and setting the status to IO_REPLY
 *
 * TODO: this needs some sort of timeout / too many tries mechanism
 * */
static int _ipcmsg_to_event(io_buf_t * const buf)
{
	ipc_msg_t inc_msg_hdr = { 0 }; // incoming IPC message
	ipc_msg_t * inc_msg_full = NULL;
	event_t out_ev = { 0 }; // outgoing (parsed) app event

	uint16_t payload_len;
	size_t total_len;

	uint64_t timestamp;

	if (buf->filled < sizeof(ipc_msg_t)) {
		/* Persist buffer, try again (unless buf->status is no longer OK) */
		return 1;
	}

	memcpy(&inc_msg_hdr, buf->_buf, sizeof(ipc_msg_t)); 
	payload_len = ntohs(inc_msg_hdr.len);
	total_len = sizeof(ipc_msg_t) + payload_len;

	if (total_len > KATANA_IPC_MAX_PAYLOAD) {
		LOG_WARNF("incoming IPC message reported length is too large %u",
			payload_len);
		/* Drain the entire buffer */
		// MAYBE TODO: Drain just this message? Hard to know how much is bad.
		return -1;
	}
	else if (buf->filled < total_len) {
		// TODO: Not an issue for now, but if I expand the maximum length of
		// an IPC message, this may cap out the buffer before we can reach the
		// total length.

		/* Message waiting on more data */
		return 1;
	}

	inc_msg_full = alloca(total_len);
	ASSERT_ALLOC(inc_msg_full, 1);

	io_drain((char *) inc_msg_full, buf, total_len);

	/* TODO: Check the opcode for a status check or if there's actually an
	 * event to send (branch the following)
	 *
	 * ^^ (dispatch to a function to fill the reply)
	 *
	 * ^^ I don't love that this logic will end up here. If we had a local
	 * ipc unit (i.e. not ipc_common.c) I'd prefer it in there for sure, since
	 * this is an ipc-level request, never parsing to an event, which
	 * transmitting and obtaining those is the responsibility of this unit.
	 * */

	timestamp = (uint64_t) ntohl(inc_msg_full->ts_upper);
	timestamp = timestamp << 32;
	timestamp += (uint64_t) ntohl(inc_msg_full->ts_lower);
	//
	out_ev.timestamp = (timestamp_t) timestamp;
	out_ev.opcode = ntohs(inc_msg_full->op);
	out_ev._origin = 1; /* event originated from IPC */

	if (payload_len > 0) {
		event_send(&out_ev, inc_msg_full->_buf, payload_len);
	}
	else {
		event_send(&out_ev, NULL, 0);
	}

	/* Drained by us, so leave the rest of the stream untouched */
	return 1;
}
