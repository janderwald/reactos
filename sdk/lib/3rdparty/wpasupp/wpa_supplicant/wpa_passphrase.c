/*
 * WPA Supplicant - ASCII passphrase to WPA PSK tool
 * Copyright (c) 2003-2005, Jouni Malinen <j@w1.fi>
 *
 * This software may be distributed under the terms of the BSD license.
 * See README for more details.
 */

#include "includes.h"
#ifdef _WIN32
/* ReactOS: no termios, the echo of the console is switched with the console mode */
#include <winsock2.h> /* before windows.h, common.h uses winsock2 */
#include <windows.h>
#ifndef STDIN_FILENO
#define STDIN_FILENO 0
#endif
#define ECHO ENABLE_ECHO_INPUT
#define TCSANOW 0
struct termios {
	DWORD c_lflag;
};

static int tcgetattr(int fd, struct termios *term)
{
	DWORD mode;

	(void) fd;
	if (!GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode)) {
		/* input is redirected, read it as it is */
		errno = ENOTTY;
		return -1;
	}
	term->c_lflag = mode;
	return 0;
}

static int tcsetattr(int fd, int action, const struct termios *term)
{
	(void) fd;
	(void) action;
	return SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), term->c_lflag) ?
		0 : -1;
}
#else /* _WIN32 */
#include <termios.h>
#endif /* _WIN32 */

#include "common.h"
#include "crypto/sha1.h"


int main(int argc, char *argv[])
{
	struct termios term;
	unsigned char psk[32];
	int i;
	char *ssid, *passphrase, buf[64], *pos;
	size_t len;

	if (argc < 2) {
		printf("usage: wpa_passphrase <ssid> [passphrase]\n"
			"\nIf passphrase is left out, it will be read from "
			"stdin\n");
		return 1;
	}

	ssid = argv[1];

	if (argc > 2) {
		passphrase = argv[2];
	} else {
		bool ctrl_echo, notty = false;

		fprintf(stderr, "# reading passphrase from stdin\n");
		if (tcgetattr(STDIN_FILENO, &term) < 0) {
			if (errno == ENOTTY) {
				notty = true;
				goto read_pw;
			}
			perror("tcgetattr");
			return 1;
		}
		ctrl_echo = term.c_lflag & ECHO;
		term.c_lflag &= ~ECHO;
		if (ctrl_echo && tcsetattr(STDIN_FILENO, TCSANOW, &term) < 0) {
			perror("tcsetattr:error disabling echo");
			return 1;
		}
	read_pw:
		if (fgets(buf, sizeof(buf), stdin) == NULL) {
			fprintf(stderr, "Failed to read passphrase\n");
			return 1;
		}
		term.c_lflag |= ECHO;
		if (!notty &&
		    ctrl_echo && tcsetattr(STDIN_FILENO, TCSANOW, &term) < 0) {
			perror("tcsetattr:error enabling echo");
			return 1;
		}
		buf[sizeof(buf) - 1] = '\0';
		pos = buf;
		while (*pos != '\0') {
			if (*pos == '\r' || *pos == '\n') {
				*pos = '\0';
				break;
			}
			pos++;
		}
		passphrase = buf;
	}

	len = os_strlen(passphrase);
	if (len < 8 || len > 63) {
		fprintf(stderr, "Passphrase must be 8..63 characters\n");
		return 1;
	}
	if (has_ctrl_char((u8 *) passphrase, len)) {
		fprintf(stderr, "Invalid passphrase character\n");
		return 1;
	}

	if (pbkdf2_sha1(passphrase, (u8 *) ssid, os_strlen(ssid), 4096, psk, 32)
	    != 0) {
		fprintf(stderr, "Error in pbkdf2_sha1()\n");
		return 1;
	}

	printf("network={\n");
	printf("\tssid=\"%s\"\n", ssid);
	printf("\t#psk=\"%s\"\n", passphrase);
	printf("\tpsk=");
	for (i = 0; i < 32; i++)
		printf("%02x", psk[i]);
	printf("\n");
	printf("}\n");

	return 0;
}
