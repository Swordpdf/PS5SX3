// RPCS3-PS5: the toast relay, a small program the title sends to the console's ELF loader (127.0.0.1:9021) to put a
// PS5 notification on the screen in its place (see ps5_toast.h).
//
// Why a separate program: a rich notification (a picture, a title and a line under it, and a sound of the system's,
// such as the trophy ding) is posted with libSceNotification's sceNotificationSend(), and a homebrew title's process
// cannot load that library (sceKernelLoadStartModule answers 0x80020063 on 11.xx and 12.xx, as PS5SX2 found on
// 2026-10-05). A program the ELF loader starts runs as a system process, where the library loads. The title also
// cannot see /data (its sandbox has /app0 only), and the system's interface cannot read the title's /app0: so the
// picture travels inside this program too, and the program writes it under /data before it posts the notification
// that names it.
//
// The title takes this program's file as built (it is embedded in the title), finds g_toast by its marker, and writes
// a toast_header there, then the notification's JSON and its picture's PNG. This program writes the PNG to the path
// the header names (only under /data/rpcs3-ps5/, and only when the same file is not there yet), names it in the JSON
// as /user/data/... when that path shows the file (the system's interface may have no /data: see ui_path), posts the
// JSON as a logged notification of the system user (0xFE: a notification that is not logged never shows on the
// console), and waits three seconds before it ends: the library shows the notification from a thread of its own,
// which an ending process would unload under it. The ELF loader closes the title's connection when this program
// ends, which tells the title that the next toast may go.
//
// Built with the payload SDK (tools: rpcs3/ps5/CMakeLists.txt) and linked against its libSceNotification stub.
//
// Licence: GPL-2.0-or-later, unlike the title's GPL-2.0-only (PS5SX3's clean-licence build, 2026-12-04). The relay's binary is linked
// with the payload SDK's start-up code and libraries (GPL-3.0-or-later), so the binary as a whole is under GPL-3.0-or-later, which this
// file's "or later" allows. It is a program of its own: the title carries its file as data and hands it to the console's ELF loader,
// which runs it in a process of its own; nothing of it is linked into the title.
//
// SPDX-License-Identifier: GPL-2.0-or-later

#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int sceNotificationSend(int user_id, bool logged, const char* json);

// Must match ps5_toast.cpp.
#define TOAST_MARKER "PS5SX3-TOAST-RELAY-1"
#define TOAST_ROOM (768 * 1024)
#define TOAST_MAGIC 0x54535054u // "TPST"
#define TOAST_DIR "/data/rpcs3-ps5/"
#define TOAST_UI_PREFIX "/user"       // /user/data/...: the console's /data/... as the system's interface opens it (ui_path)
#define TOAST_URL_FIELD "\"url\":\""  // how the title's JSON names the picture (ps5::toast::make_json)

struct toast_header
{
	uint32_t magic;
	uint32_t header_size;   // sizeof(struct toast_header)
	uint32_t json_size;     // the JSON's bytes (a NUL follows them)
	uint32_t icon_size;     // the PNG's bytes after the JSON's NUL, or 0
	char icon_path[464];    // where the PNG goes (the JSON names it), or empty
};

// The title's toast, in the file (an initialised array, so that it is in the file and the title can find it).
__attribute__((used, aligned(16))) volatile char g_toast[TOAST_ROOM] = TOAST_MARKER;

// The JSON as posted when its picture's path was changed (ui_path, with_url): a few bytes longer than the title's, which is at
// most TOAST_ROOM less the header and the NUL.
static char g_posted[TOAST_ROOM];

static bool safe_path(const char* path)
{
	return strncmp(path, TOAST_DIR, sizeof(TOAST_DIR) - 1) == 0 && !strstr(path, "/../") && !strstr(path, "/./") &&
		strlen(path) < 400 && path[strlen(path) - 1] != '/';
}

// Creates the folders above `path` (each 0777, so that FTP can manage them).
static void make_parents(const char* path)
{
	char dir[512];
	snprintf(dir, sizeof(dir), "%s", path);

	for (char* p = dir + 1; *p; p++)
	{
		if (*p == '/')
		{
			*p = '\0';
			mkdir(dir, 0777);
			*p = '/';
		}
	}
}

static void write_icon(const char* path, const char* data, uint32_t size)
{
	struct stat st;

	if (stat(path, &st) == 0 && st.st_size == (off_t)size)
	{
		return; // named by its contents: the same picture is there already
	}

	make_parents(path);

	char temporary[512];
	snprintf(temporary, sizeof(temporary), "%s.part", path);
	const int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC, 0666);

	if (fd < 0)
	{
		return; // the notification shows without its picture
	}

	uint32_t done = 0;

	while (done < size)
	{
		const ssize_t n = write(fd, data + done, size - done);

		if (n <= 0)
		{
			break;
		}

		done += (uint32_t)n;
	}

	close(fd);

	if (done == size)
	{
		rename(temporary, path);
	}
	else
	{
		unlink(temporary);
	}
}

// The picture's path as the system's interface can open it: true with /user/data/... in `out` when the JSON is to name that one
// instead of `path`. The interface opens the picture itself, in its own view of the file system, which has /user (it reads
// /user/app/<title>/sce_sys/pic0.dds) but, on the owner's PS5 Pro (firmware 11.40, OnionHEN set-up, 2026-11-05), no /data:
// "[SceShellUI][Pss] scePssNativeFileOpen - Failed to open file(/data/rpcs3-ps5/toasts/<hash>.png) error code(-2147352574)"
// (ENOENT) in the klog, and the toasts showed no picture. /user/data is the same folder: a /data/... picture is named
// /user/data/... when that path shows the file (a regular file of the same size), as PS5SX2 2.40 does (OrbisToastPath, where the
// open errors were gone on that console); anything else is left as it is.
static bool ui_path(const char* path, char* out, size_t out_size)
{
	struct stat at_data;
	struct stat at_user;

	if (strncmp(path, "/data/", 6) != 0)
	{
		return false;
	}

	const int n = snprintf(out, out_size, TOAST_UI_PREFIX "%s", path);

	return n > 0 && (size_t)n < out_size && stat(path, &at_data) == 0 && stat(out, &at_user) == 0 && S_ISREG(at_user.st_mode) &&
		at_data.st_size == at_user.st_size;
}

// `json` with its picture's TOAST_URL_FIELD `from` written as `to`, into `out` (out_size bytes with the NUL). False (`out` is not
// to be used) when the JSON does not name `from` that way, or the result does not fit. The title writes such a path as it is (its
// quote() escapes nothing among letters, digits, '/', '-' and '.'), and escapes every quote inside a text, so a message that
// quotes the field is not taken for it.
static bool with_url(const char* json, const char* from, const char* to, char* out, size_t out_size)
{
	char field[512];
	const int n = snprintf(field, sizeof(field), TOAST_URL_FIELD "%s\"", from);

	if (n <= 0 || (size_t)n >= sizeof(field))
	{
		return false;
	}

	const char* const at = strstr(json, field);

	if (!at)
	{
		return false;
	}

	const size_t head = (size_t)(at - json) + sizeof(TOAST_URL_FIELD) - 1;
	const size_t from_size = strlen(from);
	const size_t to_size = strlen(to);
	const size_t json_size = strlen(json);

	if (json_size - from_size + to_size + 1 > out_size)
	{
		return false;
	}

	memcpy(out, json, head);
	memcpy(out + head, to, to_size);
	memcpy(out + head + to_size, json + head + from_size, json_size - head - from_size + 1); // the rest, with its NUL
	return true;
}

int main(void)
{
	const struct toast_header* header = (const struct toast_header*)g_toast;

	if (header->magic != TOAST_MAGIC || header->header_size != sizeof(struct toast_header) || header->json_size == 0 ||
		(uint64_t)sizeof(struct toast_header) + header->json_size + 1 + header->icon_size > TOAST_ROOM)
	{
		return 1; // sent as built, or by a title that does not match this program
	}

	const char* json = (const char*)g_toast + sizeof(struct toast_header);

	if (json[0] != '{' || json[header->json_size] != '\0')
	{
		return 1;
	}

	const char* posted = json;

	if (header->icon_size && header->icon_path[sizeof(header->icon_path) - 1] == '\0' && safe_path((const char*)header->icon_path))
	{
		const char* const icon_path = (const char*)header->icon_path;
		char user_path[512];

		write_icon(icon_path, json + header->json_size + 1, header->icon_size);

		if (ui_path(icon_path, user_path, sizeof(user_path)) && with_url(json, icon_path, user_path, g_posted, sizeof(g_posted)))
		{
			posted = g_posted;
		}
	}

	const int result = sceNotificationSend(0xFE, true, posted);
	sleep(3);
	_exit(result == 0 ? 0 : 2);
}
