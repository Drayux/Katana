#include "ipc_common.h"

#include "environment.h"

#include <arpa/inet.h>
#include <errno.h>
#include <linux/limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

struct conn_handler_args {
	int conn_fd;
	int handler_num;
	io_handler_t on_msg;
};
static void * _conn_handle_loop(void * _args);

// Creates a UNIX IPC socket where other processes can invoke katana commands
int ipc_listen(void)
{
	int status = 0; // OK
	int sockfd = -1;
	char * sockpath;
	char * err = "Failed to bind IPC socket";
	struct sockaddr_un addr = {
		.sun_family = AF_UNIX,
	};

	sockpath = ipc_get_socket_path();
	if (!sockpath) {
		LOG_ERROR("Invalid IPC socket path");
		return -1;
	}
	strcpy(addr.sun_path, sockpath);
	unlink(sockpath); // TODO: Test to be 100% sure this always returns
					  // what we expect (no symlinks, etc.)

	sockfd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (sockfd < 0) {
		err = "Failed to create IPC socket";
		goto listen_fail;
	}

	if (bind(sockfd, (struct sockaddr *) &addr, sizeof(addr)) < 0);
	else if (listen(sockfd, 20) < 0); // backlog for many short connections
	else {

		/* Success path */
		LOG_INFOF("Created IPC listener socket %s", sockpath);
		NULL_FREE(sockpath);
		return sockfd;

	}

listen_fail:
	status = -errno;

	LOG_ERRORF("%s", err);
	DESTROY_FD(sockfd);
	NULL_FREE(sockpath);

	return status ? status : sockfd;
}

/* Accepts a connection in a detached thread and passes any messages to the
 * specified command handler routine */
int ipc_handle(int sock_fd, io_handler_t on_msg)
{
	static int handler_num = 0; ++handler_num;

	int conn_fd;
	pthread_t handler_thread;

	struct conn_handler_args args = {
		.conn_fd = -1, /* populate on success */
		.handler_num = handler_num, /* debug logging */
		.on_msg = on_msg,
	};

	void * _args = malloc(sizeof(struct conn_handler_args));
	ASSERT_ALLOC(_args, -1);

	LOG_DEBUGF("incoming IPC connection (pending handler %d)",
		handler_num);
	conn_fd = accept4(sock_fd, NULL, NULL, SOCK_CLOEXEC);
	if (conn_fd <= STDERR_FILENO) {
		if (conn_fd < 0) {
			// perror("accept fail");
			LOG_ERROR("Failed accept incoming IPC connection");
		}
		else {
			LOG_ERROR("Invalid IPC client fd during accept");
		}
		return -1; // TODO: better return values
	}

	args.conn_fd = conn_fd;
	memcpy(_args, &args, sizeof(struct conn_handler_args));

	if (pthread_create(&handler_thread, NULL, &_conn_handle_loop, _args)) {
		LOG_ERRORF("failed to spawn IPC connection handler thread (handler %d)",
			handler_num);
		NULL_FREE(_args);
		return -1; // TODO: better return values
	}

	LOG_DEBUGF("spawn new IPC connection handler thread (handler %d)",
		handler_num);

	return pthread_detach(handler_thread);
}

// Checks if the socket exists and connects to it if so. Returns socket fd on
// success, -errno otherwise.
// Call close on returned fd when done only on success
int ipc_connect(void)
{
	int status = 0; // OK
	int sockfd = -1;
	char * sockpath;
	struct sockaddr_un addr = {
		.sun_family = AF_UNIX,
	};

	sockpath = ipc_get_socket_path();
	if (!sockpath) {
		LOG_ERROR("Invalid IPC socket path");
		return -1;
	}
	strcpy(addr.sun_path, sockpath);
	free(sockpath);

	if ((sockfd = socket(AF_UNIX, SOCK_STREAM, 0)) < 0) {
		status = -errno;

		LOG_ERROR("Failed to create IPC socket");
		return status;
	}

	if (connect(sockfd, (struct sockaddr *) &addr, sizeof(addr)) != 0) {
		status = -errno;

		/* No error to log: This is a normal path when checking if the socket
		 * exists */
		close(sockfd);
		return status;
	}

	return status ? status : sockfd;
}

/* NOTE: All host -> network conversions happen here, NOT BEFORE!
 * Katana should trust the values of this at any point outside this function. */
int ipc_send(int send_fd, ipc_msg_t * msg)
{
	int status = 0;
	ssize_t bytes_sent = 0;

	void * msg_ptr = NULL;
	size_t bytes_remaining = -1;

	if (!msg) {
		LOG_ERROR("Send NULL msg");
		return -1;
	}
	else if (msg->len > KATANA_IPC_MAX_PAYLOAD) {
		LOG_ERROR("App command exceeds maximum send size");
		return -1;
	}

	/* Send just the header */
	msg_ptr = msg;
	bytes_remaining = sizeof(ipc_msg_t);
	while (bytes_remaining > 0) {
		bytes_sent = send(send_fd, msg_ptr, bytes_remaining, MSG_NOSIGNAL);
		if (bytes_sent < 0) {
			if (errno == EINTR) {
				continue;
			}
			status = -errno;
			break;
		}
		msg_ptr += bytes_sent;
		bytes_remaining -= bytes_sent;
	}

	/* Send the payload (if any) */
	bytes_remaining = msg->len;
	while (!status && bytes_remaining > 0) {
		bytes_sent = send(send_fd, msg_ptr, bytes_remaining, MSG_NOSIGNAL);
		if (bytes_sent < 0) {
			if (errno == EINTR) {
				continue;
			}
			status = -errno;
			break;
		}
		msg_ptr += bytes_sent;
		bytes_remaining -= bytes_sent;
	}

	if (status < 0) {
		perror("write fail");
	}
	else if (status > 0) {
		LOG_DEBUGF("App command %s dropped because the pipe was busy",
			app_cmd_to_str(msg->op));
	}

	return status;
}

// TODO: This is another function where I want a consistent string retrieval
// pattern. Not sure if it's worht the memory to make a bunch of static
// path_max buffers?
char * ipc_get_socket_path(void)
{
	size_t len;
	char runtime_dir[PATH_MAX];
	char socket_path[PATH_MAX];
	char * rptr;
	char const * format;

	getXDGruntimeDir(runtime_dir, sizeof(runtime_dir));
	if ((len = strlen(runtime_dir)) == 0) {
		fprintf(stderr, "Failed to get LibreSplit socket path.\n");
		return NULL;
	}

	format = (runtime_dir[len - 1] == '/') ? "%s%s" : "%s/%s";
	len = snprintf(socket_path, PATH_MAX, format, runtime_dir, KATANA_IPC_PATH);

	rptr = malloc(len + 1);
	ASSERT_ALLOC(rptr, NULL);

	strcpy(rptr, socket_path);
	return rptr;
}

int ipc_unlink_socket_path(void)
{
	int rval = 1; // TODO: New return value format
	char * socket_path;

	if ((socket_path = ipc_get_socket_path())) {
		rval = unlink(socket_path);
		free(socket_path);
	}

	return rval;
}

/* This function is meant to be general form for most any IPC -- notably,
 * katana interally uses an event_t struct which needn't be exposed outside of
 * that.
 *
 * This handler is meant to read from a connection for as long as it is open
 * and not requesting a graceful exit (latter part TODO!)
 *
 * It uses katana's (aka my) IO interface, so the handler passed to this thread
 * determines how this thread behaves. Notably, the unparsed io_buf will be
 * passed to the handler. The handler may preserve and extract from this buf as
 * it pleases.
 *
 * If the thread should reply, the handler should exclusively populate the
 * IO buffer with the message to write, and set the buffer status to IO_REPLY.
 *
 * (TODO: probably more important stuff to document) */
static void * _conn_handle_loop(void * _args)
{
	struct conn_handler_args const * args = _args;

	io_buf_t * conn_buf = NULL;

	int const conn_fd = args->conn_fd;
	int const handler_num = args->handler_num;
	io_handler_t on_msg = args->on_msg;
	NULL_FREE(_args);

	if (conn_fd <= 0) {
		goto handler_exit;
	}

	conn_buf = io_buf_create(KATANA_IPC_MAX_PAYLOAD);
	if (!conn_buf) {
		goto handler_exit;
	}

	/* Loop on the connection, passing received bytes to on_msg */
	LOG_DEBUGF("IPC connection handler pre-read/write (handler %d)",
		handler_num);
	while (!conn_buf->status) {
		//
		io_read(conn_fd, conn_buf, on_msg, NULL);
		//
		if (conn_buf->status == IO_REPLY) {
			// io_write(conn_fd, conn_buf, NULL, NULL);
			// ^^ conn_buf->status is reset if this call succeeds
			LOG_DEBUG("TODO: use ipc_send to reply");
		}
	}

	/* --- */

handler_exit:
	/* NOTE: No reporter for this thread since we don't expect it to last the
	 * lifetime of the program */
	LOG_INFOF("IPC connection handler exit; status %d (handler %d)",
		conn_buf->status, handler_num);
	NULL_FREE(conn_buf);

	if (conn_fd > STDERR_FILENO) {
		close(conn_fd);
	}
	return NULL;
}
