/*
 * Minimal command line editing
 * Copyright (c) 2010, Jouni Malinen <j@w1.fi>
 *
 * This software may be distributed under the terms of the BSD license.
 * See README for more details.
 */

#include "includes.h"

#include "common.h"
#include "eloop.h"
#include "edit.h"


#define CMD_BUF_LEN 4096
static char cmdbuf[CMD_BUF_LEN];
static int cmdbuf_pos = 0;
static const char *ps2 = NULL;

static void *edit_cb_ctx;
static void (*edit_cmd_cb)(void *ctx, char *cmd);
static void (*edit_eof_cb)(void *ctx);


#ifdef _WIN32
/*
 * ReactOS: eloop_win can only wait for sockets and events, not for stdin.
 * A thread reads whole lines, the console does the line editing, and hands
 * each one to the event loop through an event.
 */
static HANDLE edit_line_ready;
static HANDLE edit_line_done;
static volatile int edit_line_eof;


static DWORD WINAPI edit_read_thread(LPVOID arg)
{
	for (;;) {
		if (fgets(cmdbuf, sizeof(cmdbuf), stdin) == NULL)
			edit_line_eof = 1;
		SetEvent(edit_line_ready);
		if (edit_line_eof)
			break;
		/* cmdbuf belongs to the event loop until the line is handled */
		WaitForSingleObject(edit_line_done, INFINITE);
	}
	return 0;
}


static void edit_line_handler(void *eloop_ctx, void *user_ctx)
{
	size_t len;

	if (edit_line_eof) {
		edit_eof_cb(edit_cb_ctx);
		return;
	}

	len = os_strlen(cmdbuf);
	while (len > 0 && (cmdbuf[len - 1] == '\n' || cmdbuf[len - 1] == '\r'))
		cmdbuf[--len] = '\0';

	edit_cmd_cb(edit_cb_ctx, cmdbuf);
	printf("%s> ", ps2 ? ps2 : "");
	fflush(stdout);

	SetEvent(edit_line_done);
}


int edit_init(void (*cmd_cb)(void *ctx, char *cmd),
	      void (*eof_cb)(void *ctx),
	      char ** (*completion_cb)(void *ctx, const char *cmd, int pos),
	      void *ctx, const char *history_file, const char *ps)
{
	HANDLE thread;

	edit_cb_ctx = ctx;
	edit_cmd_cb = cmd_cb;
	edit_eof_cb = eof_cb;
	ps2 = ps;
	edit_line_eof = 0;

	edit_line_ready = CreateEvent(NULL, FALSE, FALSE, NULL);
	edit_line_done = CreateEvent(NULL, FALSE, FALSE, NULL);
	if (edit_line_ready == NULL || edit_line_done == NULL)
		goto fail;

	if (eloop_register_event(edit_line_ready, sizeof(edit_line_ready),
				 edit_line_handler, NULL, NULL) < 0)
		goto fail;

	thread = CreateThread(NULL, 0, edit_read_thread, NULL, 0, NULL);
	if (thread == NULL) {
		eloop_unregister_event(edit_line_ready,
				       sizeof(edit_line_ready));
		goto fail;
	}
	CloseHandle(thread);

	printf("%s> ", ps2 ? ps2 : "");
	fflush(stdout);

	return 0;

fail:
	if (edit_line_ready)
		CloseHandle(edit_line_ready);
	if (edit_line_done)
		CloseHandle(edit_line_done);
	edit_line_ready = edit_line_done = NULL;
	return -1;
}


void edit_deinit(const char *history_file,
		 int (*filter_cb)(void *ctx, const char *cmd))
{
	/* the reader thread may still wait in fgets(), the events stay valid
	 * for it, the process exits after this */
	if (edit_line_ready)
		eloop_unregister_event(edit_line_ready,
				       sizeof(edit_line_ready));
}

#else /* _WIN32 */

static void edit_read_char(int sock, void *eloop_ctx, void *sock_ctx)
{
	int c;
	unsigned char buf[1];
	int res;

	res = read(sock, buf, 1);
	if (res < 0)
		perror("read");
	if (res <= 0) {
		edit_eof_cb(edit_cb_ctx);
		return;
	}
	c = buf[0];

	if (c == '\r' || c == '\n') {
		cmdbuf[cmdbuf_pos] = '\0';
		cmdbuf_pos = 0;
		edit_cmd_cb(edit_cb_ctx, cmdbuf);
		printf("%s> ", ps2 ? ps2 : "");
		fflush(stdout);
		return;
	}

	if (c == '\b') {
		if (cmdbuf_pos > 0)
			cmdbuf_pos--;
		return;
	}

	if (c >= 32 && c <= 255) {
		if (cmdbuf_pos < (int) sizeof(cmdbuf) - 1) {
			cmdbuf[cmdbuf_pos++] = c;
		}
	}
}


int edit_init(void (*cmd_cb)(void *ctx, char *cmd),
	      void (*eof_cb)(void *ctx),
	      char ** (*completion_cb)(void *ctx, const char *cmd, int pos),
	      void *ctx, const char *history_file, const char *ps)
{
	edit_cb_ctx = ctx;
	edit_cmd_cb = cmd_cb;
	edit_eof_cb = eof_cb;
	eloop_register_read_sock(STDIN_FILENO, edit_read_char, NULL, NULL);
	ps2 = ps;

	printf("%s> ", ps2 ? ps2 : "");
	fflush(stdout);

	return 0;
}


void edit_deinit(const char *history_file,
		 int (*filter_cb)(void *ctx, const char *cmd))
{
	eloop_unregister_read_sock(STDIN_FILENO);
}

#endif /* _WIN32 */


void edit_clear_line(void)
{
}


void edit_redraw(void)
{
	cmdbuf[cmdbuf_pos] = '\0';
	printf("\r> %s", cmdbuf);
}
