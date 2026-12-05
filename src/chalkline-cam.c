/*
 * Chalkline Cam for OBS: shows the Chalkline Cam phone camera in OBS with no typing and almost no delay.
 *
 * - Finds the phone by itself. Over USB first (when the phone is plugged in with USB debugging on, like DroidCam:
 *   "adb forward" maps the phone's ports to this computer), then on the Wi-Fi: knocks on port 9001 of every address
 *   on the computer's networks; the phone answers with one line of JSON (its ports).
 * - Receives the phone's frames over a plain TCP connection (the phone's "direct" port), the way DroidCam does: each
 *   encoded frame arrives with a small header and is decoded at once. No SRT delay window, no MPEG-TS container
 *   holding a frame back. Phones without the direct port are received over SRT (MPEG-TS) instead.
 * - Decodes with the FFmpeg that ships with OBS and shows each frame the moment it is decoded (unbuffered async
 *   source), like a webcam, instead of queueing it like the Media Source does.
 *
 * Windows only for now. Built against OBS 33 (libobs) and FFmpeg 8.1 (the versions OBS 33 ships).
 */

#define FD_SETSIZE 512
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <winerror.h>

#include <obs-module.h>
#include <util/platform.h>
/* From util/threading.h, declared here so the pthreads headers aren't needed. */
EXPORT void os_set_thread_name(const char *name);

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>

#include <stdio.h>
#include <string.h>

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("Wonderz")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Chalkline Cam: the phone camera in OBS over Wi-Fi, found automatically, with low delay.";
}

#define LOGI(fmt, ...) blog(LOG_INFO, "[chalkline-cam] " fmt, ##__VA_ARGS__)
#define LOGW(fmt, ...) blog(LOG_WARNING, "[chalkline-cam] " fmt, ##__VA_ARGS__)

#define BEACON_PORT 9001        /* Chalkline Cam (the phone camera) answers here */
#define SLIDES_BEACON_PORT 9011 /* Chalkline on the iPad (the slides) answers here: the two never get mixed up */
#define USB_BEACON_PORT 9101 /* this computer's ends of the "adb forward" for USB */
#define USB_DIRECT_PORT 9102

struct phone {
	char ip[64];
	char name[128];
	int port;
	int direct_port; /* 0: this phone only speaks SRT */
	bool usb;        /* reached through adb: ip is 127.0.0.1 */
	int latency_ms;
};

struct cam {
	obs_source_t *source;
	HANDLE thread;
	volatile LONG stop;    /* the source is being destroyed */
	volatile LONG restart; /* settings changed: reconnect */

	CRITICAL_SECTION lock; /* guards the settings below */
	char manual[128];      /* optional fixed phone address */
	bool audio;
	bool usb;              /* look for the phone on USB first */
	int latency_ms;        /* 0 = use the phone's own */

	char last_ip[64]; /* the phone found last time, tried first */
	bool slides;      /* the Chalkline Slides source: looks for the iPad, not a phone camera */
};

static int beacon_port(const struct cam *c)
{
	return c->slides ? SLIDES_BEACON_PORT : BEACON_PORT;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Finding the phone                                                                                            */

static bool ask_phone_at(const char *ip, int port, int timeout_ms, bool slides, struct phone *out)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return false;

	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_port = htons((u_short)port);
	if (inet_pton(AF_INET, ip, &a.sin_addr) != 1) {
		closesocket(s);
		return false;
	}

	u_long nb = 1;
	ioctlsocket(s, FIONBIO, &nb);
	connect(s, (struct sockaddr *)&a, sizeof(a));
	fd_set w;
	FD_ZERO(&w);
	FD_SET(s, &w);
	struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
	if (select(0, NULL, &w, NULL, &tv) != 1) {
		closesocket(s);
		return false;
	}
	nb = 0;
	ioctlsocket(s, FIONBIO, &nb);
	DWORD rt = 1000;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rt, sizeof(rt));

	char buf[1024];
	int got = 0;
	while (got < (int)sizeof(buf) - 1) {
		int n = recv(s, buf + got, (int)sizeof(buf) - 1 - got, 0);
		if (n <= 0)
			break;
		got += n;
		if (memchr(buf, '\n', got))
			break;
	}
	closesocket(s);
	if (got <= 0)
		return false;
	buf[got] = 0;

	obs_data_t *d = obs_data_create_from_json(buf);
	if (!d)
		return false;
	bool ok = strcmp(obs_data_get_string(d, "app"), slides ? "chalkline" : "chalklinecam") == 0;
	if (ok) {
		snprintf(out->ip, sizeof(out->ip), "%s", ip);
		snprintf(out->name, sizeof(out->name), "%s", obs_data_get_string(d, "name"));
		out->port = (int)obs_data_get_int(d, "port");
		out->latency_ms = (int)obs_data_get_int(d, "latency");
		out->direct_port = (int)obs_data_get_int(d, "direct");
		if (out->port <= 0)
			out->port = 9000;
		if (out->latency_ms <= 0)
			out->latency_ms = 80;
	}
	obs_data_release(d);
	return ok;
}

static bool ask_phone(const struct cam *c, const char *ip, int timeout_ms, struct phone *out)
{
	return ask_phone_at(ip, beacon_port(c), timeout_ms, c->slides, out);
}

/* ---- USB, through adb (the phone needs USB debugging on) ----------------------------------------------------- */

static char adb_path[MAX_PATH];

static bool file_exists(const char *path)
{
	DWORD a = GetFileAttributesA(path);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

/* adb from the Android SDK, the copy DroidCam ships inside OBS, or one on the PATH. */
static bool find_adb(void)
{
	if (adb_path[0])
		return true;
	char base[MAX_PATH], p[MAX_PATH];
	if (GetEnvironmentVariableA("LOCALAPPDATA", base, sizeof(base))) {
		snprintf(p, sizeof(p), "%s\\Android\\Sdk\\platform-tools\\adb.exe", base);
		if (file_exists(p))
			goto FOUND;
	}
	const char *pf[] = {"ProgramFiles", "ProgramW6432"};
	for (int i = 0; i < 2; i++) {
		if (GetEnvironmentVariableA(pf[i], base, sizeof(base))) {
			snprintf(p, sizeof(p), "%s\\obs-studio\\data\\obs-plugins\\droidcam-obs\\adb\\adb.exe", base);
			if (file_exists(p))
				goto FOUND;
		}
	}
	if (SearchPathA(NULL, "adb.exe", NULL, sizeof(p), p, NULL))
		goto FOUND;
	return false;
FOUND:
	snprintf(adb_path, sizeof(adb_path), "%s", p);
	LOGI("using adb: %s", adb_path);
	return true;
}

/* Runs adb with the given arguments, no window, and returns its output (up to out_size). */
static bool run_adb(const char *args, char *out, int out_size, DWORD timeout_ms)
{
	if (!find_adb())
		return false;
	SECURITY_ATTRIBUTES sa = {sizeof(sa), NULL, TRUE};
	HANDLE rd = NULL, wr = NULL;
	if (!CreatePipe(&rd, &wr, &sa, 0))
		return false;
	SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);

	char cmd[MAX_PATH + 256];
	snprintf(cmd, sizeof(cmd), "\"%s\" %s", adb_path, args);
	STARTUPINFOA si = {sizeof(si)};
	si.dwFlags = STARTF_USESTDHANDLES;
	si.hStdOutput = wr;
	si.hStdError = wr;
	si.hStdInput = NULL;
	PROCESS_INFORMATION pi = {0};
	BOOL ok = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
	CloseHandle(wr);
	if (!ok) {
		CloseHandle(rd);
		return false;
	}
	int got = 0;
	DWORD n;
	uint64_t until = os_gettime_ns() + (uint64_t)timeout_ms * 1000000ULL;
	for (;;) {
		DWORD avail = 0;
		if (!PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL))
			break; /* adb finished and closed its end */
		if (avail && got < out_size - 1) {
			if (!ReadFile(rd, out + got, (avail < (DWORD)(out_size - 1 - got) ? avail : (DWORD)(out_size - 1 - got)), &n, NULL))
				break;
			got += (int)n;
			continue;
		}
		if (WaitForSingleObject(pi.hProcess, 20) == WAIT_OBJECT_0 && !avail) {
			/* collect anything left */
			while (PeekNamedPipe(rd, NULL, 0, NULL, &avail, NULL) && avail && got < out_size - 1 &&
			       ReadFile(rd, out + got, (avail < (DWORD)(out_size - 1 - got) ? avail : (DWORD)(out_size - 1 - got)), &n, NULL))
				got += (int)n;
			break;
		}
		if (os_gettime_ns() > until) {
			TerminateProcess(pi.hProcess, 1);
			break;
		}
	}
	out[got] = 0;
	DWORD code = 1;
	GetExitCodeProcess(pi.hProcess, &code);
	CloseHandle(pi.hProcess);
	CloseHandle(pi.hThread);
	CloseHandle(rd);
	return code == 0;
}

/* If a phone is plugged in with USB debugging on, maps its ports here and asks it. */
static bool find_phone_usb(struct phone *out)
{
	char buf[2048];
	/* "adb devices" also starts the adb server the first time (a few seconds). */
	if (!run_adb("devices", buf, sizeof(buf), 8000))
		return false;
	char serial[64] = {0};
	for (char *line = strtok(buf, "\r\n"); line; line = strtok(NULL, "\r\n")) {
		char *tab = strchr(line, '\t');
		if (tab && strcmp(tab + 1, "device") == 0) {
			*tab = 0;
			snprintf(serial, sizeof(serial), "%s", line);
			break;
		}
	}
	if (!serial[0])
		return false;

	char args[160];
	snprintf(args, sizeof(args), "-s %s forward tcp:%d tcp:%d", serial, USB_BEACON_PORT, BEACON_PORT);
	if (!run_adb(args, buf, sizeof(buf), 4000))
		return false;
	if (!ask_phone_at("127.0.0.1", USB_BEACON_PORT, 800, false, out))
		return false; /* plugged in, but Chalkline Cam isn't open */
	if (out->direct_port <= 0)
		return false; /* an older phone app: SRT is UDP and can't go through adb */
	snprintf(args, sizeof(args), "-s %s forward tcp:%d tcp:%d", serial, USB_DIRECT_PORT, out->direct_port);
	if (!run_adb(args, buf, sizeof(buf), 4000))
		return false;
	out->direct_port = USB_DIRECT_PORT;
	out->usb = true;
	return true;
}

/* Knocks on port 9001 of every address in the /24 networks this computer is on, all at once. */
static bool scan_networks(struct cam *c, struct phone *out)
{
	ULONG size = 32 * 1024;
	IP_ADAPTER_ADDRESSES *list = malloc(size);
	if (GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
				 NULL, list, &size) == ERROR_BUFFER_OVERFLOW) {
		free(list);
		list = malloc(size);
		if (GetAdaptersAddresses(AF_INET,
					 GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
					 NULL, list, &size) != NO_ERROR) {
			free(list);
			return false;
		}
	}

	bool found = false;
	for (IP_ADAPTER_ADDRESSES *ad = list; ad && !found && !c->stop; ad = ad->Next) {
		if (ad->OperStatus != IfOperStatusUp || ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
			continue;
		for (IP_ADAPTER_UNICAST_ADDRESS *ua = ad->FirstUnicastAddress; ua && !found; ua = ua->Next) {
			struct sockaddr_in *sin = (struct sockaddr_in *)ua->Address.lpSockaddr;
			if (sin->sin_family != AF_INET)
				continue;
			uint32_t me = ntohl(sin->sin_addr.s_addr);
			if ((me >> 16) == 0xA9FE) /* 169.254: no network */
				continue;
			uint32_t base = me & 0xFFFFFF00u;

			SOCKET socks[254];
			int n = 0;
			for (uint32_t h = 1; h <= 254; h++) {
				uint32_t ipn = base | h;
				socks[h - 1] = INVALID_SOCKET;
				if (ipn == me)
					continue;
				SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
				if (s == INVALID_SOCKET)
					continue;
				u_long nb = 1;
				ioctlsocket(s, FIONBIO, &nb);
				struct sockaddr_in a = {0};
				a.sin_family = AF_INET;
				a.sin_port = htons((u_short)beacon_port(c));
				a.sin_addr.s_addr = htonl(ipn);
				connect(s, (struct sockaddr *)&a, sizeof(a));
				socks[h - 1] = s;
				n++;
			}

			/* Collect who answered within ~0.6 s. */
			uint64_t until = os_gettime_ns() + 600000000ULL;
			bool done[254] = {0};
			while (!found && !c->stop && os_gettime_ns() < until) {
				fd_set w, e;
				FD_ZERO(&w);
				FD_ZERO(&e);
				int any = 0;
				for (int i = 0; i < 254; i++) {
					if (socks[i] != INVALID_SOCKET && !done[i]) {
						FD_SET(socks[i], &w);
						FD_SET(socks[i], &e);
						any++;
					}
				}
				if (!any)
					break;
				struct timeval tv = {0, 100000};
				if (select(0, NULL, &w, &e, &tv) <= 0)
					continue;
				for (int i = 0; i < 254 && !found; i++) {
					if (socks[i] == INVALID_SOCKET || done[i])
						continue;
					if (FD_ISSET(socks[i], &e)) {
						done[i] = true;
					} else if (FD_ISSET(socks[i], &w)) {
						done[i] = true;
						char ip[64];
						struct in_addr ia;
						ia.s_addr = htonl(base | (uint32_t)(i + 1));
						inet_ntop(AF_INET, &ia, ip, sizeof(ip));
						closesocket(socks[i]);
						socks[i] = INVALID_SOCKET;
						if (ask_phone(c, ip, 600, out))
							found = true;
					}
				}
			}
			for (int i = 0; i < 254; i++)
				if (socks[i] != INVALID_SOCKET)
					closesocket(socks[i]);
		}
	}
	free(list);
	return found;
}

static bool find_phone(struct cam *c, struct phone *out)
{
	char manual[128], last[64];
	bool usb_ok;
	EnterCriticalSection(&c->lock);
	usb_ok = c->usb;
	snprintf(manual, sizeof(manual), "%s", c->manual);
	snprintf(last, sizeof(last), "%s", c->last_ip);
	LeaveCriticalSection(&c->lock);

	if (manual[0])
		return ask_phone(c, manual, 800, out);
	if (usb_ok && !c->slides && find_phone_usb(out)) /* a cable beats the Wi-Fi (Android phones only) */
		return true;
	if (last[0] && ask_phone(c, last, 500, out))
		return true;
	return scan_networks(c, out);
}

/* ------------------------------------------------------------------------------------------------------------ */
/* Receiving and showing                                                                                        */

static int interrupt_cb(void *opaque)
{
	struct cam *c = opaque;
	return c->stop || c->restart;
}

static enum video_format obs_format(int f)
{
	switch (f) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_YUV422P:
	case AV_PIX_FMT_YUVJ422P:
		return VIDEO_FORMAT_I422;
	case AV_PIX_FMT_YUV444P:
	case AV_PIX_FMT_YUVJ444P:
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_YUV420P10LE:
		return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	default:
		return VIDEO_FORMAT_NONE;
	}
}

static void show_video(struct cam *c, AVFrame *f)
{
	enum video_format fmt = obs_format(f->format);
	if (fmt == VIDEO_FORMAT_NONE)
		return;
	struct obs_source_frame2 o = {0};
	for (int i = 0; i < MAX_AV_PLANES && i < AV_NUM_DATA_POINTERS; i++) {
		o.data[i] = f->data[i];
		o.linesize[i] = f->linesize[i] < 0 ? 0 : (uint32_t)f->linesize[i];
	}
	o.width = (uint32_t)f->width;
	o.height = (uint32_t)f->height;
	o.format = fmt;
	o.range = (f->color_range == AVCOL_RANGE_JPEG || f->format == AV_PIX_FMT_YUVJ420P) ? VIDEO_RANGE_FULL
											  : VIDEO_RANGE_PARTIAL;
	enum video_colorspace cs = VIDEO_CS_601;
	if (f->colorspace == AVCOL_SPC_BT709)
		cs = VIDEO_CS_709;
	video_format_get_parameters_for_format(cs, o.range, fmt, o.color_matrix, o.color_range_min,
					       o.color_range_max);
	o.timestamp = os_gettime_ns(); /* show it now */
	obs_source_output_video2(c->source, &o);
}

struct audio_clock {
	bool set;
	int64_t pts0;
	uint64_t ns0;
};

static void play_audio(struct cam *c, AVFrame *f, AVRational tb, struct audio_clock *clk)
{
	enum audio_format fmt;
	switch (f->format) {
	case AV_SAMPLE_FMT_FLTP:
		fmt = AUDIO_FORMAT_FLOAT_PLANAR;
		break;
	case AV_SAMPLE_FMT_FLT:
		fmt = AUDIO_FORMAT_FLOAT;
		break;
	case AV_SAMPLE_FMT_S16:
		fmt = AUDIO_FORMAT_16BIT;
		break;
	case AV_SAMPLE_FMT_S16P:
		fmt = AUDIO_FORMAT_16BIT_PLANAR;
		break;
	default:
		return;
	}
	int ch = f->ch_layout.nb_channels;
	struct obs_source_audio a = {0};
	for (int i = 0; i < MAX_AV_PLANES && i < AV_NUM_DATA_POINTERS; i++)
		a.data[i] = f->data[i];
	a.frames = (uint32_t)f->nb_samples;
	a.speakers = ch == 1 ? SPEAKERS_MONO : SPEAKERS_STEREO;
	a.format = fmt;
	a.samples_per_sec = (uint32_t)f->sample_rate;

	/* Keep the audio's own spacing (smooth sound), anchored to when it arrived; re-anchor if it drifts. */
	uint64_t now = os_gettime_ns();
	int64_t pts = f->pts != AV_NOPTS_VALUE ? f->pts : f->best_effort_timestamp;
	if (pts == AV_NOPTS_VALUE) {
		a.timestamp = now;
	} else {
		if (!clk->set) {
			clk->set = true;
			clk->pts0 = pts;
			clk->ns0 = now;
		}
		int64_t off = av_rescale_q(pts - clk->pts0, tb, (AVRational){1, 1000000000});
		uint64_t ts = clk->ns0 + (uint64_t)(off < 0 ? 0 : off);
		int64_t drift = (int64_t)(now - ts);
		if (drift > 150000000LL || drift < -150000000LL) {
			clk->pts0 = pts;
			clk->ns0 = now;
			ts = now;
		}
		a.timestamp = ts;
	}
	obs_source_output_audio(c->source, &a);
}

static void set_low_delay(AVCodecContext *ctx)
{
	ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
	ctx->flags2 |= AV_CODEC_FLAG2_FAST;
	ctx->thread_type = FF_THREAD_SLICE; /* frame threads would hold frames back */
	ctx->thread_count = 0;
}

static AVCodecContext *open_decoder(AVStream *st, bool low_delay)
{
	const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
	if (!codec)
		return NULL;
	AVCodecContext *ctx = avcodec_alloc_context3(codec);
	if (!ctx)
		return NULL;
	if (avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
		avcodec_free_context(&ctx);
		return NULL;
	}
	if (low_delay)
		set_low_delay(ctx);
	ctx->pkt_timebase = st->time_base;
	if (avcodec_open2(ctx, codec, NULL) < 0) {
		avcodec_free_context(&ctx);
		return NULL;
	}
	return ctx;
}


/* ---- The direct connection ----------------------------------------------------------------------------------- */
/* Every message from the phone: type (1 byte), flags (1), time in microseconds (8, big-endian), length (4), bytes. */
enum { T_VIDEO_CODEC = 1, T_VIDEO = 2, T_AUDIO_CONFIG = 3, T_AUDIO = 4 };
#define MAX_MESSAGE (16 * 1024 * 1024)

/* Reads exactly n bytes; gives up when the source stops, restarts, or the phone has been silent for 4 s. */
static bool recv_all(struct cam *c, SOCKET s, uint8_t *buf, int n)
{
	int got = 0, quiet_ms = 0;
	while (got < n) {
		if (c->stop || c->restart)
			return false;
		int r = recv(s, (char *)buf + got, n - got, 0);
		if (r > 0) {
			got += r;
			quiet_ms = 0;
		} else if (r == SOCKET_ERROR && WSAGetLastError() == WSAETIMEDOUT) {
			quiet_ms += 250;
			if (quiet_ms >= 4000)
				return false;
		} else {
			return false;
		}
	}
	return true;
}

static SOCKET connect_tcp(const char *ip, int port, int timeout_ms)
{
	SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s == INVALID_SOCKET)
		return s;
	struct sockaddr_in a = {0};
	a.sin_family = AF_INET;
	a.sin_port = htons((u_short)port);
	inet_pton(AF_INET, ip, &a.sin_addr);
	u_long nb = 1;
	ioctlsocket(s, FIONBIO, &nb);
	connect(s, (struct sockaddr *)&a, sizeof(a));
	fd_set w, e;
	FD_ZERO(&w);
	FD_ZERO(&e);
	FD_SET(s, &w);
	FD_SET(s, &e);
	struct timeval tv = {timeout_ms / 1000, (timeout_ms % 1000) * 1000};
	if (select(0, NULL, &w, &e, &tv) != 1 || !FD_ISSET(s, &w)) {
		closesocket(s);
		return INVALID_SOCKET;
	}
	nb = 0;
	ioctlsocket(s, FIONBIO, &nb);
	BOOL on = TRUE;
	setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&on, sizeof(on));
	DWORD rt = 250;
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rt, sizeof(rt));
	int rcvbuf = 512 * 1024;
	setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof(rcvbuf));
	return s;
}

static AVCodecContext *open_decoder_id(enum AVCodecID id, const uint8_t *extra, int extra_len, bool low_delay)
{
	const AVCodec *codec = avcodec_find_decoder(id);
	if (!codec)
		return NULL;
	AVCodecContext *ctx = avcodec_alloc_context3(codec);
	if (!ctx)
		return NULL;
	if (extra && extra_len > 0) {
		ctx->extradata = av_mallocz(extra_len + AV_INPUT_BUFFER_PADDING_SIZE);
		memcpy(ctx->extradata, extra, extra_len);
		ctx->extradata_size = extra_len;
	}
	if (low_delay)
		set_low_delay(ctx);
	ctx->pkt_timebase = (AVRational){1, 1000000};
	if (avcodec_open2(ctx, codec, NULL) < 0) {
		avcodec_free_context(&ctx);
		return NULL;
	}
	return ctx;
}

static uint64_t read_be64(const uint8_t *b)
{
	uint64_t v = 0;
	for (int i = 0; i < 8; i++)
		v = (v << 8) | b[i];
	return v;
}

/* Returns true if the phone answered on the direct port (even if it later went away). */
static bool receive_direct(struct cam *c, const struct phone *p)
{
	bool want_audio;
	EnterCriticalSection(&c->lock);
	want_audio = c->audio;
	LeaveCriticalSection(&c->lock);

	SOCKET s = connect_tcp(p->ip, p->direct_port, 1500);
	if (s == INVALID_SOCKET)
		return false;
	LOGI("connected to %s (%s), direct%s", p->name, p->ip, p->usb ? " over USB" : "");
	if (!p->usb)
		snprintf(c->last_ip, sizeof(c->last_ip), "%s", p->ip);

	AVCodecContext *vd = NULL, *ad = NULL;
	AVPacket *pkt = av_packet_alloc();
	AVFrame *fr = av_frame_alloc();
	struct audio_clock clk = {0};
	uint8_t *buf = NULL;
	int cap = 0;
	bool logged = false;

	for (;;) {
		uint8_t h[14];
		if (!recv_all(c, s, h, sizeof(h)))
			break;
		int type = h[0];
		int flags = h[1];
		int64_t pts = (int64_t)read_be64(h + 2);
		int len = (int)((uint32_t)h[10] << 24 | (uint32_t)h[11] << 16 | (uint32_t)h[12] << 8 | h[13]);
		if (len < 0 || len > MAX_MESSAGE) {
			LOGW("bad message from the phone (%d bytes)", len);
			break;
		}
		if (cap < len + AV_INPUT_BUFFER_PADDING_SIZE) {
			cap = len + AV_INPUT_BUFFER_PADDING_SIZE;
			uint8_t *nb = av_realloc(buf, cap);
			if (!nb)
				break;
			buf = nb;
		}
		if (len && !recv_all(c, s, buf, len))
			break;
		memset(buf + len, 0, AV_INPUT_BUFFER_PADDING_SIZE);

		switch (type) {
		case T_VIDEO_CODEC:
			if (vd)
				avcodec_free_context(&vd);
			vd = open_decoder_id(len >= 4 && memcmp(buf, "hevc", 4) == 0 ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264,
					     NULL, 0, true);
			if (!vd)
				LOGW("no video decoder");
			break;
		case T_AUDIO_CONFIG:
			if (ad)
				avcodec_free_context(&ad);
			clk.set = false;
			if (want_audio)
				ad = open_decoder_id(AV_CODEC_ID_AAC, buf, len, false);
			break;
		case T_VIDEO:
		case T_AUDIO: {
			AVCodecContext *dec = type == T_VIDEO ? vd : ad;
			if (!dec || !len)
				break;
			pkt->data = buf;
			pkt->size = len;
			pkt->pts = pts;
			pkt->dts = pts;
			pkt->flags = (type == T_VIDEO && (flags & 1)) ? AV_PKT_FLAG_KEY : 0;
			if (avcodec_send_packet(dec, pkt) >= 0) {
				while (avcodec_receive_frame(dec, fr) >= 0) {
					if (dec == vd) {
						if (!logged) {
							LOGI("live: %s %dx%d, direct", avcodec_get_name(vd->codec_id), fr->width,
							     fr->height);
							logged = true;
						}
						show_video(c, fr);
					} else {
						play_audio(c, fr, (AVRational){1, 1000000}, &clk);
					}
					av_frame_unref(fr);
				}
			}
			pkt->data = NULL;
			pkt->size = 0;
			break;
		}
		default:
			break; /* newer phone app: skip what this plugin doesn't know */
		}
	}
	LOGI("disconnected from %s", p->ip);

	closesocket(s);
	av_free(buf);
	av_frame_free(&fr);
	av_packet_free(&pkt);
	if (ad)
		avcodec_free_context(&ad);
	if (vd)
		avcodec_free_context(&vd);
	return true;
}

/* ---- SRT (phones without the direct port) -------------------------------------------------------------------- */

static void receive(struct cam *c, const struct phone *p)
{
	int latency;
	bool want_audio;
	EnterCriticalSection(&c->lock);
	latency = c->latency_ms > 0 ? c->latency_ms : p->latency_ms;
	if (latency < 50) /* below this a lost Wi-Fi packet can't be sent again in time */
		latency = 50;
	want_audio = c->audio;
	LeaveCriticalSection(&c->lock);

	char url[256];
	snprintf(url, sizeof(url), "srt://%s:%d?mode=caller&transtype=live&latency=%d&connect_timeout=3000&timeout=4000000",
		 p->ip, p->port, latency * 1000);

	AVFormatContext *ic = avformat_alloc_context();
	ic->interrupt_callback.callback = interrupt_cb;
	ic->interrupt_callback.opaque = c;
	ic->flags |= AVFMT_FLAG_NOBUFFER;

	AVDictionary *opts = NULL;
	av_dict_set(&opts, "fflags", "nobuffer", 0);
	av_dict_set(&opts, "probesize", "500000", 0);
	av_dict_set(&opts, "analyzeduration", "700000", 0);

	LOGI("connecting to %s (%s), delay buffer %d ms", p->name, p->ip, latency);
	int err = avformat_open_input(&ic, url, NULL, &opts);
	av_dict_free(&opts);
	if (err < 0) {
		char e[128];
		av_strerror(err, e, sizeof(e));
		LOGW("could not connect to %s: %s", p->ip, e);
		return;
	}
	ic->max_analyze_duration = 700000;
	if (avformat_find_stream_info(ic, NULL) < 0) {
		LOGW("no picture from %s", p->ip);
		avformat_close_input(&ic);
		return;
	}

	int vi = av_find_best_stream(ic, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
	int ai = want_audio ? av_find_best_stream(ic, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0) : -1;
	AVCodecContext *vd = vi >= 0 ? open_decoder(ic->streams[vi], true) : NULL;
	AVCodecContext *ad = ai >= 0 ? open_decoder(ic->streams[ai], false) : NULL;
	if (!vd) {
		LOGW("no video decoder");
		if (ad)
			avcodec_free_context(&ad);
		avformat_close_input(&ic);
		return;
	}

	if (!p->usb)
		snprintf(c->last_ip, sizeof(c->last_ip), "%s", p->ip);
	LOGI("live: %s %dx%d", avcodec_get_name(vd->codec_id), vd->width, vd->height);

	AVPacket *pkt = av_packet_alloc();
	AVFrame *fr = av_frame_alloc();
	struct audio_clock clk = {0};
	AVRational atb = ai >= 0 ? ic->streams[ai]->time_base : (AVRational){1, 90000};

	while (!c->stop && !c->restart) {
		err = av_read_frame(ic, pkt);
		if (err < 0)
			break;
		AVCodecContext *dec = pkt->stream_index == vi ? vd : (pkt->stream_index == ai ? ad : NULL);
		if (dec && avcodec_send_packet(dec, pkt) >= 0) {
			while (avcodec_receive_frame(dec, fr) >= 0) {
				if (dec == vd)
					show_video(c, fr);
				else
					play_audio(c, fr, atb, &clk);
				av_frame_unref(fr);
			}
		}
		av_packet_unref(pkt);
	}
	LOGI("disconnected from %s", p->ip);

	av_frame_free(&fr);
	av_packet_free(&pkt);
	if (ad)
		avcodec_free_context(&ad);
	avcodec_free_context(&vd);
	avformat_close_input(&ic);
}

static DWORD WINAPI cam_thread(LPVOID param)
{
	struct cam *c = param;
	os_set_thread_name("chalkline-cam");
	while (!c->stop) {
		InterlockedExchange(&c->restart, 0);
		struct phone p = {0};
		if (find_phone(c, &p)) {
			/* The fast connection, if the phone has one. A knock can be turned away for a moment (the phone is
			 * between two connections), so knock a few times before falling back to SRT, which can break up the
			 * picture on a busy Wi-Fi. */
			bool direct = false;
			for (int tries = 0; p.direct_port > 0 && tries < 4 && !c->stop && !c->restart; tries++) {
				if ((direct = receive_direct(c, &p)))
					break;
				Sleep(700);
			}
			if (!direct && !c->slides && !c->stop && !c->restart) { /* the iPad has no SRT */
				if (p.direct_port > 0)
					LOGW("%s did not answer on the fast connection; using SRT (slower)", p.ip);
				receive(c, &p);
			}
			if (!c->stop && !c->restart)
				obs_source_output_video2(c->source, NULL); /* no frozen picture while the phone is away */
		}
		for (int i = 0; i < 10 && !c->stop && !c->restart; i++)
			Sleep(100);
	}
	return 0;
}

/* ------------------------------------------------------------------------------------------------------------ */
/* The OBS source                                                                                               */

static const char *cam_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "Chalkline Cam (phone)";
}

static void cam_update(void *data, obs_data_t *settings)
{
	struct cam *c = data;
	EnterCriticalSection(&c->lock);
	snprintf(c->manual, sizeof(c->manual), "%s", obs_data_get_string(settings, "address"));
	c->audio = obs_data_get_bool(settings, "audio");
	c->usb = obs_data_get_bool(settings, "usb");
	c->latency_ms = (int)obs_data_get_int(settings, "latency");
	LeaveCriticalSection(&c->lock);
	InterlockedExchange(&c->restart, 1);
}

static void *cam_start(obs_data_t *settings, obs_source_t *source, bool slides)
{
	struct cam *c = bzalloc(sizeof(*c));
	c->source = source;
	c->slides = slides;
	InitializeCriticalSection(&c->lock);
	obs_source_set_async_unbuffered(source, true);
	cam_update(c, settings);
	c->restart = 0;
	c->thread = CreateThread(NULL, 0, cam_thread, c, 0, NULL);
	return c;
}

static void *cam_create(obs_data_t *settings, obs_source_t *source)
{
	return cam_start(settings, source, false);
}

static void *slides_create(obs_data_t *settings, obs_source_t *source)
{
	return cam_start(settings, source, true);
}

static void cam_destroy(void *data)
{
	struct cam *c = data;
	InterlockedExchange(&c->stop, 1);
	if (c->thread) {
		WaitForSingleObject(c->thread, 10000);
		CloseHandle(c->thread);
	}
	DeleteCriticalSection(&c->lock);
	bfree(c);
}

static void cam_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "address", "");
	obs_data_set_default_bool(settings, "audio", true);
	obs_data_set_default_bool(settings, "usb", true);
	obs_data_set_default_int(settings, "latency", 0);
}

static obs_properties_t *cam_properties(void *unused)
{
	UNUSED_PARAMETER(unused);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_text(props, "info",
				"Open Chalkline Cam on the phone, on the same Wi-Fi. The camera appears by itself.",
				OBS_TEXT_INFO);
	obs_properties_add_text(props, "address", "Phone address (empty = find it automatically)", OBS_TEXT_DEFAULT);
	obs_properties_add_bool(props, "audio", "Use the phone's microphone");
	obs_property_t *usb = obs_properties_add_bool(props, "usb", "Use the USB cable when the phone is plugged in");
	obs_property_set_long_description(
		usb, "Needs USB debugging on the phone. A cable has no Wi-Fi delay and keeps the phone charged.");
	obs_property_t *lat = obs_properties_add_int(props, "latency", "Delay buffer (ms, 0 = the phone's setting)", 0,
						    1000, 10);
	obs_property_set_long_description(
		lat, "Only for older phone apps that send with SRT. Time allowed to re-send pieces lost on the Wi-Fi.");
	return props;
}

static struct obs_source_info chalkline_cam_source = {
	.id = "chalkline_cam_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = cam_name,
	.create = cam_create,
	.destroy = cam_destroy,
	.update = cam_update,
	.get_defaults = cam_defaults,
	.get_properties = cam_properties,
	.icon_type = OBS_ICON_TYPE_CAMERA,
};

/* The slides from Chalkline on the iPad: only the page area (no tool bars, no messages), sent the same fast way as the
 * camera. No sound: the teacher's microphone comes from the camera or the computer. */
static const char *slides_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "Chalkline Slides (iPad)";
}

static void slides_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "address", "");
	obs_data_set_default_bool(settings, "audio", false);
	obs_data_set_default_bool(settings, "usb", false);
	obs_data_set_default_int(settings, "latency", 0);
}

static obs_properties_t *slides_properties(void *unused)
{
	UNUSED_PARAMETER(unused);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_text(
		props, "info",
		"Open Chalkline on the iPad, on the same Wi-Fi. The pages appear by themselves (the first time each day, tap Allow when the iPad asks to record the screen).",
		OBS_TEXT_INFO);
	obs_properties_add_text(props, "address", "iPad address (empty = find it automatically)", OBS_TEXT_DEFAULT);
	return props;
}

static struct obs_source_info chalkline_slides_source = {
	.id = "chalkline_slides_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = slides_name,
	.create = slides_create,
	.destroy = cam_destroy,
	.update = cam_update,
	.get_defaults = slides_defaults,
	.get_properties = slides_properties,
	.icon_type = OBS_ICON_TYPE_DESKTOP_CAPTURE,
};

bool obs_module_load(void)
{
	WSADATA wsa;
	WSAStartup(MAKEWORD(2, 2), &wsa);
	avformat_network_init();
	obs_register_source(&chalkline_cam_source);
	obs_register_source(&chalkline_slides_source);
	LOGI("loaded");
	return true;
}

void obs_module_unload(void)
{
	avformat_network_deinit();
	WSACleanup();
}
