#pragma once

/* NOTE: This file might be better described as IPC client, rather than "common"
 * The name was selected as this is the functionality that is common amongst
 * any katana IPC, where everything uses the client functionality, but only the
 * main program hosts a server. */

#include "common.h"
#include "io_common.h"
#include "timer_common.h"

#include <stddef.h>
#include <stdint.h>

#define KATANA_IPC_PATH "katana.sock"
#define KATANA_IPC_MAX_PAYLOAD (512u)

/* Shared enum type between IPC and internal EVENT messages */
typedef enum {
	APP_CMD_ERROR = -1,
	APP_CMD_NONE = 0, // poll timeout (maybe, this is a TODO idea)
	APP_CMD_QUIT,     // issues a quit command (might not exit right away)
	APP_CMD_LOAD,
	APP_CMD_SAVE,
	APP_CMD_CANCEL,   // aka "stop"
	APP_CMD_START,
	APP_CMD_SPLIT,
	APP_CMD_SKIP,
	APP_CMD_UNDO,
	// TODO: The rest of the split commands
	APP_CMD_SCAN = 128,
	APP_CMD_ACCEPT,
	APP_CMD_DEBUG,
	//
	__APP_CMD_MAX, // TODO: Is this necessary?
} app_cmd_t;

/* ^^ TODO -- considering the alternative:
#define APP_CMD_NONE 0
#define APP_CMD_QUIT 1
#define APP_CMD_START 2
// ...
typedef uint16_t app_cmd_t
 */

/* IPC event struct -- Katana converts this into an event_t after read.
 * Members of this struct will be in network byte order. */
typedef struct __attribute__((__packed__)) {
	uint32_t ts_upper; // timestamp most significant 4 bytes
	uint32_t ts_lower; // ^^ ----- least significant 4 bytes
	uint16_t op; // app_cmd_t
	uint16_t len;
	//
	uint8_t _buf[];
} ipc_msg_t;

int ipc_listen(void);
int ipc_handle(int sock_fd, io_handler_t on_msg); /* incoming connection handler */
int ipc_connect(void);
int ipc_send(int send_fd, ipc_msg_t * msg);
char * ipc_get_socket_path(void);
int ipc_unlink_socket_path(void);
// void ipc_set_send_fd(int fd);

// TODO: Considering a couple extra versions if need be:
// - ipc_send_cmd (wrapper to create a command object, send it, and free it)
// - ipc_new_msg (public subroutine of the above to make a message struct)

/* TODO: Not sure if it's worth having these anymore, leaving them as a
 * reminder to consider down the road --
 *
static inline ssize_t ipc_send_yield(ipc_msg_t * msg)
{
	return ipc_send(msg, true);
}
static inline ssize_t ipc_send_drop(ipc_msg_t * msg)
{
	return ipc_send(msg, false);
}
 */

static inline char const * app_cmd_to_str(app_cmd_t cmd)
{
	switch (cmd) {
		case APP_CMD_ERROR:
			return "ERROR";
		case APP_CMD_NONE:
			return "NONE";
		case APP_CMD_QUIT:
			return "QUIT";
		case APP_CMD_LOAD:
			return "LOAD";
		case APP_CMD_SAVE:
			return "SAVE";
		case APP_CMD_CANCEL:
			return "CANCEL";
		case APP_CMD_START:
			return "START";
		case APP_CMD_SPLIT:
			return "SPLIT";
		case APP_CMD_SKIP:
			return "SKIP";
		case APP_CMD_UNDO:
			return "UNDO";

		default:
			return "INVALID";
	}
}
