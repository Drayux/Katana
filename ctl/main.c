/** \file ctl.c
 * Implementation of the Libresplitctl executable
 */
#include "environment.h"
#include "io_common.h"
#include "ipc_common.h"

#include <arpa/inet.h>
#include <endian.h>
#include <linux/limits.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/**
 * Prints a small help screen.
 *
 * Shows the available commands to the user.
 */
void print_help(void)
{
	printf("Available commands:\n");
	printf("   split - Start the timer/Split if timer is running\n");
	printf("   reset - Stop the timer/Reset the timer if its stopped\n");
	printf("  cancel - Cancel the run\n");
	printf("    undo - Unsplit the timer\n");
	printf("    skip - Skip the current split\n");
	printf("    exit - Closes LibreSplit\n");
	printf("    help - Show this help message\n");
}

/**
 * Sends a command to LibreSplit via Unix Socket.
 *
 * @param cmd The LibreSplit command to send
 * @return True if the command is successfully sent, false otherwise.
 */
/* bool sendToLibreSplit(CTLCommand const cmd)
{
	char runtime_dir[PATH_MAX - 17];
	getXDGruntimeDir(runtime_dir, sizeof(runtime_dir));
	if (strlen(runtime_dir) == 0) {
		fprintf(stderr, "Failed to get LibreSplit socket path.\n");
		return false;
	}

	char socket_path[PATH_MAX];
	snprintf(socket_path, PATH_MAX, "%s/%s", runtime_dir, KATANA_IPC_PATH);

	int sockfd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (sockfd == -1) {
		perror("socket fail");
		return false;
	}

	struct sockaddr_un addr = {0};
	memset(&addr, 0, sizeof(struct sockaddr_un));
	addr.sun_family = AF_UNIX;
	strcpy(addr.sun_path, socket_path);

	if (connect(sockfd, (struct sockaddr *) &addr, sizeof(addr)) == -1) {
		perror("Failed to connect to LibreSplit socket");
		close(sockfd);
		return false;
	}

	We can send arbitrarily long messages, but for now we only need to send a
	single byte Could be useful for future extensions though
	CTLMessage * ctl_msg =
		(CTLMessage *) malloc(sizeof(CTLMessage) + sizeof(cmd));
	if (!ctl_msg) {
		fprintf(stderr, "Failed to allocate memory for control message.\n");
		close(sockfd);
		return false;
	}
	ctl_msg->length = htonl(sizeof(cmd));
	memcpy(ctl_msg->message, &cmd, sizeof(cmd));

	int written = write(sockfd, ctl_msg, sizeof(CTLMessage) + sizeof(cmd));
	if (written != sizeof(CTLMessage) + sizeof(cmd)) {
		fprintf(stderr, "Failed to send command to LibreSplit.\n");
		close(sockfd);
		free(ctl_msg);
		return false;
	}
	free(ctl_msg);
	close(sockfd);

	return true;
} */

// Half-temporary helper for now!
//
// Once I have a better picture of the full scope of the needs for IPC, any
// routine of this nature will be supplied by ipc_common in the lib. That said,
// this is a sufficient location for the initial version of that code.
ipc_msg_t * create_cmd_msg(app_cmd_t cmd)
{
	ipc_msg_t * msg;

	msg = malloc(sizeof(ipc_msg_t)); /* no payload */
	ASSERT_ALLOC(msg, NULL);
	//
	msg->len = 0u;

	msg->op = htons((unsigned short) cmd); // TODO: does the compiler assert this converts safely?
	msg->ts_upper = 0u; // TODO: For now, let the main program init this (or maybe ipc_send() ???)
	msg->ts_lower = 0u;

	return msg;
}

int main(int argc, char * argv[])
{
	char const * cmd;

	int ipc_sock_fd = -1;
	ipc_msg_t * cmd_msg = NULL;

	if (argc != 2) {
		fprintf(stderr, "Error: This program accepts exactly 1 argument.\n");
		fprintf(stderr, "Try 'help' for a list of commands.\n");
		return 1;
	}
	cmd = argv[1];

	if (strcmp(cmd, "help") == 0) {
		print_help();
		return 0;
	}

	/* --- */

	ipc_sock_fd = ipc_connect();
	if (ipc_sock_fd < STDERR_FILENO) {
		fprintf(stderr, "Could not connect to Katana IPC socket.\n");
		fprintf(stderr, "Make sure the main program is running!\n");
		return -1;
	}

	/* --- */

	if (strcmp(cmd, "split") == 0) {
		// valid_arg = sendToLibreSplit(APP_CMD_SPLIT);
		cmd_msg = create_cmd_msg(APP_CMD_SPLIT);
	}
	else if (strcmp(cmd, "reset") == 0) {
		// valid_arg = sendToLibreSplit(APP_CMD_LOAD);
		cmd_msg = create_cmd_msg(APP_CMD_LOAD);
	}
	else if (strcmp(cmd, "cancel") == 0) {
		// valid_arg = sendToLibreSplit(APP_CMD_CANCEL);
		cmd_msg = create_cmd_msg(APP_CMD_CANCEL);
	}
	else if (strcmp(cmd, "undo") == 0) {
		// valid_arg = sendToLibreSplit(APP_CMD_UNDO);
		cmd_msg = create_cmd_msg(APP_CMD_UNDO);
	}
	else if (strcmp(cmd, "skip") == 0) {
		// valid_arg = sendToLibreSplit(APP_CMD_SKIP);
		cmd_msg = create_cmd_msg(APP_CMD_SKIP);
	}
	else if (strcmp(cmd, "exit") == 0) {
		// valid_arg = sendToLibreSplit(APP_CMD_QUIT);
		cmd_msg = create_cmd_msg(APP_CMD_QUIT);
	}

	if (cmd_msg) {
		/*/ Dump the header for debugging
		unsigned char * ptr = (unsigned char *) cmd_msg;
		for (int i = 0; i < sizeof(ipc_msg_t); ++i) {
			fprintf(stderr, "[%d] : %02x .", i, ptr[i]);
			fprintf(stderr, "\n");
		} //*/
		ipc_send(ipc_sock_fd, cmd_msg);
	}
	else {
		fprintf(stderr, "Unknown command: %s\n", cmd);
		fprintf(stderr, "Try 'help' for a list of valid commands.\n");
	}

	DESTROY_FD(ipc_sock_fd);
	NULL_FREE(cmd_msg);

	return 0;
}
