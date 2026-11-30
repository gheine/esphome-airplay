/*
 *
 * (c) Philippe 2019, philippe_44@outlook.com
 *
 * This software is released under the MIT License.
 * https://opensource.org/licenses/MIT
 *
 */

#include <stdio.h>

#include "platform.h"

#ifdef WIN32
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/pem.h>
#include <openssl/engine.h>
#include "mdns.h"
#include "mdnsd.h"
#else
#include "esp_pthread.h"
#include "mdns.h"
#include "mbedtls/version.h"
#include <mbedtls/x509.h>
// esphome-airplay: RSA headers and an RNG for mbedtls 3.x private-key operations
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include "esp_random.h"
#include "esp_task.h"
#endif

#include "util.h"
#include "raop.h"
#include "rtp.h"
#include "dmap_parser.h"
#include "log_util.h"

#define RTSP_STACK_SIZE 	(8*1024)
// esphome-airplay: a vanished sender cannot block the RTSP task, and a waiting second sender cannot spin or linger
#define RTSP_SOCKET_TIMEOUT_MS	2000
#define RTSP_JOIN_TIMEOUT_MS	5000
#define PENDING_IDLE_MS			5000
#define PENDING_RETRY_MS		20
#define ACCEPT_RETRY_MS			100

typedef struct raop_ctx_s {
#ifdef WIN32
	struct mdns_service *svc;
	struct mdnsd *svr;
#endif
	struct in_addr host;	// IP of bridge
	short unsigned port;    // RTSP port for AirPlay
	int sock;               // socket of the above
	struct in_addr peer;	// IP of the iDevice (airplay sender)
	bool running;
#ifdef WIN32
	pthread_t thread;
#else
	TaskHandle_t thread, joiner;
	StaticTask_t *xTaskBuffer;
	StackType_t *xStack;  // esphome-airplay: allocated apart from the context
#endif
	/* 
	 Compiler/Execution bug: if this bool is next to 'running', the rtsp_thread 
	 loop sees 'running' being set to false from at first execution ...
	*/ 
	bool abort;
	unsigned char mac[6];
	int latency;
	struct {
		char *aesiv, *aeskey;
		char *fmtp;
	} rtsp;
	struct rtp_s *rtp;
	raop_cmd_cb_t	cmd_cb;
	raop_data_cb_t	data_cb;
	// esphome-airplay: no DACP remote control (raop_cmd, remote search); the component runs it
	void *owner;
} raop_ctx_t;

#ifdef WIN32  // esphome-airplay: only the Windows mDNS server
extern struct mdnsd* glmDNSServer;
#endif
extern log_level	raop_loglevel;
static log_level 	*loglevel = &raop_loglevel;

#ifdef WIN32
static void*	rtsp_thread(void *arg);
#else
static void		rtsp_thread(void *arg);
#endif
static void		cleanup_rtsp(raop_ctx_t *ctx, bool abort);
static bool 	handle_rtsp(raop_ctx_t *ctx, int sock);
static void		set_socket_timeouts(int sock);  // esphome-airplay:
static int		serve_pending(raop_ctx_t *ctx, int pending, u32_t *since);  // esphome-airplay:

static char*	rsa_apply(unsigned char *input, int inlen, int *outlen, int mode);
static int  	base64_pad(char *src, char **padded);
static int 		base64_encode(const void *data, int size, char **str);
static int 		base64_decode(const char *str, void *data);

enum { RSA_MODE_KEY, RSA_MODE_AUTH };

static void on_dmap_string(void *ctx, const char *code, const char *name, const char *buf, size_t len);

/*----------------------------------------------------------------------------*/
struct raop_ctx_s *raop_create(uint32_t host, char *name,
						unsigned char mac[6], int latency,
						raop_cmd_cb_t cmd_cb, raop_data_cb_t data_cb,
						unsigned short port) {  // esphome-airplay: port parameter
	// esphome-airplay: the component decides where the context lives
	struct raop_ctx_s *ctx = raop_alloc_context(sizeof(struct raop_ctx_s));
	struct sockaddr_in addr;
	char id[64];
#ifdef WIN32
	socklen_t nlen = sizeof(struct sockaddr);
	char *txt[] = { "am=airesp32", "tp=UDP", "sm=false", "sv=false", "ek=1",
					"et=0,1", "md=0,1,2", "cn=0,1", "ch=2",
					"ss=16", "sr=44100", "vn=3", "txtvers=1",
					NULL };
#else
	const mdns_txt_item_t txt[] = {
		{"am", "airesp32"},
		{"tp", "UDP"},
		{"sm","false"},
		{"sv","false"},
		{"ek","1"},
		{"et","0,1"},
		// esphome-airplay: text metadata only; artwork and progress are not handled, so senders do not push them
		{"md","0"},
		{"cn","0,1"},
		{"ch","2"},
		{"ss","16"},
		{"sr","44100"},
		{"vn","3"},
		{"txtvers","1"},
	};

#endif

	if (!ctx) return NULL;

	// make sure we have a clean context
	memset(ctx, 0, sizeof(raop_ctx_t));

#ifdef WIN32
	ctx->svr = glmDNSServer;
#endif
	ctx->host.s_addr = host;
	ctx->sock = socket(AF_INET, SOCK_STREAM, 0);
	ctx->cmd_cb = cmd_cb;
	ctx->data_cb = data_cb;
	ctx->latency = min(latency, 88200);
	if (ctx->sock == -1) {
		LOG_ERROR("Cannot create listening socket");  // esphome-airplay: format
		free(ctx);
		return NULL;
	}

	memset(&addr, 0, sizeof(addr));
	addr.sin_addr.s_addr = host;
	addr.sin_family = AF_INET;
#ifdef WIN32
	ctx->port = 0;
	addr.sin_port = htons(ctx->port);
#else
	ctx->port = port;  // esphome-airplay: was fixed at 5000
	addr.sin_port = htons(ctx->port);
#endif

	if (bind(ctx->sock, (struct sockaddr *) &addr, sizeof(addr)) < 0 || listen(ctx->sock, 1)) {
		LOG_ERROR("Cannot bind or listen RTSP listener: %s", strerror(errno));
		closesocket(ctx->sock);		
		free(ctx);
		return NULL;
	}

#ifdef WIN32
	getsockname(ctx->sock, (struct sockaddr *) &addr, &nlen);
	ctx->port = ntohs(addr.sin_port);
#endif
	ctx->running = true;
		memcpy(ctx->mac, mac, 6);
	snprintf(id, 64, "%02X%02X%02X%02X%02X%02X@%s", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], name);
#ifdef WIN32
	// seems that Windows snprintf does not add NULL char if actual size > max
	id[63] = '\0';
	ctx->svc = mdnsd_register_svc(ctx->svr, id, "_raop._tcp.local", ctx->port, NULL, (const char**) txt);
	pthread_create(&ctx->thread, NULL, &rtsp_thread, ctx);
#else
    ctx->xTaskBuffer = (StaticTask_t*) heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
	ctx->xStack = raop_alloc_task_stack(RTSP_STACK_SIZE);  // esphome-airplay: the component decides where it lives
	if (!ctx->xTaskBuffer || !ctx->xStack) {  // esphome-airplay:
		LOG_ERROR("Cannot allocate the RTSP task");
		closesocket(ctx->sock);
		free(ctx->xTaskBuffer);
		free(ctx->xStack);
		free(ctx);
		return NULL;
	}

	LOG_INFO("starting mDNS with %s", id);
	// esphome-airplay: report a failed registration, the receiver cannot be found without it
	if (mdns_service_add(id, "_raop", "_tcp", ctx->port, (mdns_txt_item_t*) txt, sizeof(txt) / sizeof(mdns_txt_item_t)) != ESP_OK) {
		LOG_ERROR("Cannot register the mDNS service %s", id);
	}

	ctx->thread = xTaskCreateStaticPinnedToCore( (TaskFunction_t) rtsp_thread, "RTSP", RTSP_STACK_SIZE, ctx, 
												 ESP_TASK_PRIO_MIN + 2, ctx->xStack, ctx->xTaskBuffer, tskNO_AFFINITY);  // esphome-airplay: IDF 5 core id
#endif

	return ctx;
}

/*----------------------------------------------------------------------------*/
void raop_abort(struct raop_ctx_s *ctx) {
	LOG_INFO("[%p]: aborting RTSP session at next select() wakeup", ctx);
	ctx->abort = true;
}	

/*----------------------------------------------------------------------------*/
void raop_delete(struct raop_ctx_s *ctx) {
#ifdef WIN32
	int sock;
	struct sockaddr addr;
	socklen_t nlen = sizeof(struct sockaddr);
#endif

	if (!ctx) return;

#ifdef WIN32
	ctx->running = false;

	// wake-up thread by connecting socket, needed for freeBSD
	sock = socket(AF_INET, SOCK_STREAM, 0);
	getsockname(ctx->sock, (struct sockaddr *) &addr, &nlen);
	connect(sock, (struct sockaddr*) &addr, sizeof(addr));
	closesocket(sock);

	pthread_join(ctx->thread, NULL);
	rtp_end(ctx->rtp);

	shutdown(ctx->sock, SD_BOTH);
	closesocket(ctx->sock);

	// stop broadcasting devices
	mdns_service_remove(ctx->svr, ctx->svc);
	mdnsd_stop(ctx->svr);
#else 
	// then the RTSP task
	ctx->joiner = xTaskGetCurrentTaskHandle();
	ctx->running = false;
	
	// brute-force exit of accept() 
	shutdown(ctx->sock, SHUT_RDWR);
	closesocket(ctx->sock);

	// wait to make sure LWIP if scheduled (avoid issue with NotifyTake)	
	vTaskDelay(100 / portTICK_PERIOD_MS);
	// esphome-airplay: never hang the shutdown; the context stays allocated if the task does not stop
	if (!ulTaskNotifyTake(pdFALSE, pdMS_TO_TICKS(RTSP_JOIN_TIMEOUT_MS))) {
		LOG_ERROR("[%p]: RTSP task did not stop", ctx);
		return;
	}
	vTaskDelete(ctx->thread);
	SAFE_PTR_FREE(ctx->xTaskBuffer);
	free(ctx->xStack);  // esphome-airplay:

	// cleanup all session-created items
	cleanup_rtsp(ctx, true);
		
	mdns_service_remove("_raop", "_tcp");	
#endif

	NFREE(ctx->rtsp.aeskey);
	NFREE(ctx->rtsp.aesiv);
	NFREE(ctx->rtsp.fmtp);

	free(ctx);
}

/*----------------------------------------------------------------------------*/
#ifdef WIN32
static void *rtsp_thread(void *arg) {
#else
static void rtsp_thread(void *arg) {
#endif	
	raop_ctx_t *ctx = (raop_ctx_t*) arg;
	int  sock = -1;
	// esphome-airplay: a second connection waits here and takes over only when it sends ANNOUNCE
	int  pending = -1;
	struct in_addr pending_peer = { 0 };
	u32_t pending_since = 0;

	while (ctx->running) {
		fd_set rfds;
		struct timeval timeout = {0, 100*1000};
		int n;
		bool res = true;  // esphome-airplay: the session is not always served in an iteration

		// esphome-airplay: the waiting connection becomes the session once the current one has ended
		if (sock == -1 && pending != -1) {
			sock = pending;
			pending = -1;
			ctx->peer = pending_peer;
			ctx->abort = false;
		}

		if (sock == -1) {
			struct sockaddr_in peer;
			socklen_t addrlen = sizeof(struct sockaddr_in);

			sock = accept(ctx->sock, (struct sockaddr*) &peer, &addrlen);
			ctx->peer.s_addr = peer.sin_addr.s_addr;
			ctx->abort = false;

			if (sock != -1 && ctx->running) {
				LOG_INFO("got RTSP connection %u", sock);
				set_socket_timeouts(sock);  // esphome-airplay:
			} else {
				// esphome-airplay: a failing accept() (e.g. no free socket) is retried later instead of spinning
				if (sock == -1 && ctx->running) vTaskDelay(pdMS_TO_TICKS(ACCEPT_RETRY_MS));
				continue;
			}
		}

		FD_ZERO(&rfds);
		FD_SET(sock, &rfds);
		// esphome-airplay: watch for a second sender, or for what the waiting one sends
		FD_SET(pending == -1 ? ctx->sock : pending, &rfds);

		n = select(max(sock, max(ctx->sock, pending)) + 1, &rfds, NULL, NULL, &timeout);

		// esphome-airplay: the session keeps being served while a second connection waits
		if (n > 0 && pending == -1 && FD_ISSET(ctx->sock, &rfds)) {
			struct sockaddr_in peer;
			socklen_t addrlen = sizeof(struct sockaddr_in);
			pending = accept(ctx->sock, (struct sockaddr*) &peer, &addrlen);
			if (pending != -1) {
				pending_peer.s_addr = peer.sin_addr.s_addr;
				pending_since = gettime_ms();
				set_socket_timeouts(pending);
				LOG_INFO("[%p]: second RTSP connection %d waiting", ctx, pending);
			} else vTaskDelay(pdMS_TO_TICKS(ACCEPT_RETRY_MS));
		} else if (n > 0 && pending != -1 && FD_ISSET(pending, &rfds)) {
			pending = serve_pending(ctx, pending, &pending_since);
		}

		// esphome-airplay: an idle or half-open waiting connection must not block later senders
		if (pending != -1 && !ctx->abort && gettime_ms() - pending_since > PENDING_IDLE_MS) {
			LOG_INFO("[%p]: closing idle second RTSP connection %d", ctx, pending);
			closesocket(pending);
			pending = -1;
		}

		if (n > 0 && !ctx->abort && FD_ISSET(sock, &rfds)) res = handle_rtsp(ctx, sock);

		if (n < 0 || !res || ctx->abort) {
			cleanup_rtsp(ctx, true);
			// esphome-airplay: also report sessions that end without a TEARDOWN
			ctx->cmd_cb(RAOP_STOP);
			closesocket(sock);
			LOG_INFO("RTSP close %u", sock);
			sock = -1;
		}
	}
	
	if (sock != -1) closesocket(sock);
	if (pending != -1) closesocket(pending);  // esphome-airplay:

#ifndef WIN32
	xTaskNotifyGive(ctx->joiner);
	vTaskSuspend(NULL);
#else
	return NULL;	
#endif
}


/*----------------------------------------------------------------------------*/
// esphome-airplay: a sender that stops mid-request cannot block the RTSP task
static void set_socket_timeouts(int sock) {
	struct timeval timeout = { RTSP_SOCKET_TIMEOUT_MS / 1000, (RTSP_SOCKET_TIMEOUT_MS % 1000) * 1000 };
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
	setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
}

/*----------------------------------------------------------------------------*/
// esphome-airplay: the waiting connection may probe with OPTIONS and take over with ANNOUNCE; anything else
// (SETUP, TEARDOWN, ...) would act on the running session, so the connection is closed. Returns the socket
// that is still waiting, or -1.
static int serve_pending(raop_ctx_t *ctx, int pending, u32_t *since) {
	static const char announce[8] = "ANNOUNCE", options[8] = "OPTIONS ";
	char request[8];
	int len = recv(pending, request, sizeof(request), MSG_PEEK);

	if (len <= 0) {
		closesocket(pending);
		return -1;
	}

	if (len == (int) sizeof(request) && !memcmp(request, announce, len)) {
		LOG_INFO("[%p]: new sender takes over, dropping the current session", ctx);
		ctx->abort = true;
	} else if (len == (int) sizeof(request) && !memcmp(request, options, len)) {
		if (!handle_rtsp(ctx, pending)) {
			closesocket(pending);
			return -1;
		}
		*since = gettime_ms();
	} else if (len < (int) sizeof(request) && (!memcmp(request, announce, len) || !memcmp(request, options, len))) {
		// the rest of the method is still on its way
		vTaskDelay(pdMS_TO_TICKS(PENDING_RETRY_MS));
	} else {
		LOG_INFO("[%p]: closing second RTSP connection %d, it may only send OPTIONS or ANNOUNCE", ctx, pending);
		closesocket(pending);
		return -1;
	}

	return pending;
}

/*----------------------------------------------------------------------------*/
static bool handle_rtsp(raop_ctx_t *ctx, int sock)
{
	char *buf = NULL, *body = NULL, method[16] = "";
	key_data_t headers[HTTP_MAX_HEADERS], resp[8] = { {NULL, NULL} };  // esphome-airplay: bounded by http_parse
	int len;
	bool success = true;
	
	if (!http_parse(sock, method, headers, &body, &len)) {
		NFREE(body);
		kd_free(headers);
		return false;
	}
	
	if (strcmp(method, "OPTIONS")) {
		LOG_INFO("[%p]: received %s", ctx, method);
	}

	if ((buf = kd_lookup(headers, "Apple-Challenge")) != NULL) {
		int n;
		char *buf_pad, *p, *data_b64 = NULL, data[32];

		LOG_INFO("[%p]: challenge %s", ctx, buf);
		
		// esphome-airplay: use the address this connection arrived on, which follows DHCP changes
		{
			struct sockaddr_in local;
			socklen_t local_len = sizeof(local);
			if (!getsockname(sock, (struct sockaddr*) &local, &local_len)) ctx->host = local.sin_addr;
			else if (S_ADDR(ctx->host) == INADDR_ANY) S_ADDR(ctx->host) = get_localhost(NULL);
		}

		// need to pad the base64 string as apple device don't
		base64_pad(buf, &buf_pad);

		// esphome-airplay: decode into a buffer of the input's size; data[] only takes the first 22 bytes
		{
			char *decoded = malloc(strlen(buf_pad) + 1);
			int dlen = decoded ? base64_decode(buf_pad, decoded) : -1;
			dlen = dlen < 0 ? 0 : min(dlen, 32-10);
			if (dlen) memcpy(data, decoded, dlen);
			NFREE(decoded);
			p = data + dlen;
		}
		p = (char*) memcpy(p, &S_ADDR(ctx->host), 4) + 4;
		p = (char*) memcpy(p, ctx->mac, 6) + 6;
		memset(p, 0, 32 - (p - data));
		p = rsa_apply((unsigned char*) data, 32, &n, RSA_MODE_AUTH);
		// esphome-airplay: rsa_apply returns NULL when signing fails
		if (p) {
			n = base64_encode(p, n, &data_b64);

			// remove padding as well (seems to be optional now)
			for (n = strlen(data_b64) - 1; n > 0 && data_b64[n] == '='; data_b64[n--] = '\0');

			kd_add(resp, "Apple-Response", data_b64);
		} else success = false;

		NFREE(p);
		NFREE(buf_pad);
		NFREE(data_b64);
	}
	
	if (!strcmp(method, "OPTIONS")) {

		kd_add(resp, "Public", "ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER");

	// esphome-airplay: an ANNOUNCE needs its SDP body, and a second SETUP would leak the running RTP session
	} else if ((!strcmp(method, "ANNOUNCE") && !body) || (!strcmp(method, "SETUP") && ctx->rtp)) {

		success = false;

	} else if (!strcmp(method, "ANNOUNCE")) {
		char *padded, *p;

		NFREE(ctx->rtsp.aeskey);
		NFREE(ctx->rtsp.aesiv);
		NFREE(ctx->rtsp.fmtp);

		// esphome-airplay: strextract() returns NULL for an attribute without a value
		if ((p = strcasestr(body, "rsaaeskey")) != NULL && (p = strextract(p, ":", "\r\n")) != NULL) {
			unsigned char *aeskey;
			int len, outlen;

			base64_pad(p, &padded);
			aeskey = malloc(strlen(padded));
			len = base64_decode(padded, aeskey);
			ctx->rtsp.aeskey = rsa_apply(aeskey, len, &outlen, RSA_MODE_KEY);
			// esphome-airplay: rtp.c uses 16 key bytes; refuse a stream whose key did not decrypt to that
			if (ctx->rtsp.aeskey && outlen != 16) NFREE(ctx->rtsp.aeskey);
			if (!ctx->rtsp.aeskey) success = false;

			NFREE(p);
			NFREE(aeskey);
			NFREE(padded);
		}

		if ((p = strcasestr(body, "aesiv")) != NULL && (p = strextract(p, ":", "\r\n")) != NULL) {  // esphome-airplay:
			base64_pad(p, &padded);
			ctx->rtsp.aesiv = malloc(strlen(padded));
			// esphome-airplay: rtp.c copies 16 IV bytes
			if (base64_decode(padded, ctx->rtsp.aesiv) != 16) {
				NFREE(ctx->rtsp.aesiv);
				success = false;
			}

			NFREE(p);
			NFREE(padded);
		}

		if ((p = strcasestr(body, "fmtp")) != NULL && (p = strextract(p, ":", "\r\n")) != NULL) {  // esphome-airplay:
			ctx->rtsp.fmtp = strdup(p);
			NFREE(p);
		}

		// esphome-airplay: tell the component who is sending, by device name or else by address
		if ((buf = kd_lookup(headers, "X-Apple-Client-Name")) != NULL) ctx->cmd_cb(RAOP_SENDER, buf);
		else ctx->cmd_cb(RAOP_SENDER, inet_ntoa(ctx->peer));
		// esphome-airplay: the component runs the DACP remote control, on the address of this connection
		ctx->cmd_cb(RAOP_REMOTE, kd_lookup(headers, "DACP-ID"), kd_lookup(headers, "Active-Remote"), (u32_t) S_ADDR(ctx->peer));

	} else if (!strcmp(method, "SETUP") && ((buf = kd_lookup(headers, "Transport")) != NULL)) {
		char *p;
		rtp_resp_t rtp = { 0 };
		short unsigned tport = 0, cport = 0;
		uint8_t *buffer = NULL;
		size_t size = 0;

		// we are about to stream, do something if needed and optionally give buffers to play with
		success = ctx->cmd_cb(RAOP_SETUP, &buffer, &size);

		if ((p = strcasestr(buf, "timing_port")) != NULL) sscanf(p, "%*[^=]=%hu", &tport);
		if ((p = strcasestr(buf, "control_port")) != NULL) sscanf(p, "%*[^=]=%hu", &cport);

		rtp = rtp_init(ctx->peer, ctx->latency,	ctx->rtsp.aeskey, ctx->rtsp.aesiv,
					   ctx->rtsp.fmtp, cport, tport, buffer, size, ctx->cmd_cb, ctx->data_cb);
						
		ctx->rtp = rtp.ctx;
		
		if ( (cport * tport * rtp.cport * rtp.tport * rtp.aport) != 0 && rtp.ctx) {
			char *transport;
			asprintf(&transport, "RTP/AVP/UDP;unicast;mode=record;control_port=%u;timing_port=%u;server_port=%u", rtp.cport, rtp.tport, rtp.aport);
			LOG_DEBUG("[%p]: audio=(%hu:%hu), timing=(%hu:%hu), control=(%hu:%hu)", ctx, 0, rtp.aport, tport, rtp.tport, cport, rtp.cport);
			kd_add(resp, "Transport", transport);
			kd_add(resp, "Session", "DEADBEEF");
			free(transport);
		} else {
			success = false;
			LOG_INFO("[%p]: cannot start session, missing ports", ctx);
		}

	} else if (!strcmp(method, "RECORD")) {
		unsigned short seqno = 0;
		unsigned rtptime = 0;
		char *p;

		if (ctx->latency) {
			char latency[6];
			snprintf(latency, 6, "%u", ctx->latency);
			kd_add(resp, "Audio-Latency", latency);
		}

		buf = kd_lookup(headers, "RTP-Info");
		if (buf && (p = strcasestr(buf, "seq")) != NULL) sscanf(p, "%*[^=]=%hu", &seqno);
		if (buf && (p = strcasestr(buf, "rtptime")) != NULL) sscanf(p, "%*[^=]=%u", &rtptime);

		if (ctx->rtp) rtp_record(ctx->rtp, seqno, rtptime);

		success = ctx->cmd_cb(RAOP_STREAM);

	}  else if (!strcmp(method, "FLUSH")) {
		unsigned short seqno = 0;
		unsigned rtptime = 0;
		char *p;

		// esphome-airplay: RTP-Info is optional on FLUSH
		buf = kd_lookup(headers, "RTP-Info");
		if (buf && (p = strcasestr(buf, "seq")) != NULL) sscanf(p, "%*[^=]=%hu", &seqno);
		if (buf && (p = strcasestr(buf, "rtptime")) != NULL) sscanf(p, "%*[^=]=%u", &rtptime);

		// only send FLUSH if useful (discards frames above buffer head and top)
		if (ctx->rtp && rtp_flush(ctx->rtp, seqno, rtptime, true)) {
			success = ctx->cmd_cb(RAOP_FLUSH);
			rtp_flush_release(ctx->rtp);
		}	

	}  else if (!strcmp(method, "TEARDOWN")) {

		cleanup_rtsp(ctx, false);
		success = ctx->cmd_cb(RAOP_STOP);

	} else if (!strcmp(method, "SET_PARAMETER")) {
		char *p;

		if (body && (p = strcasestr(body, "volume")) != NULL) {
			float volume;

			// esphome-airplay: a malformed volume is ignored instead of passing an uninitialised value
			if (sscanf(p, "%*[^:]:%f", &volume) == 1) {
				LOG_INFO("[%p]: SET PARAMETER volume %f", ctx, volume);
				volume = (volume == -144.0) ? 0 : (1 + volume / 30);
				success = ctx->cmd_cb(RAOP_VOLUME, volume);
			}
		} else if (body && (p = strcasestr(body, "progress")) != NULL) {
			int start, current, stop = 0;

			// we want ms, not s
			sscanf(p, "%*[^:]:%u/%u/%u", &start, &current, &stop);
			current = ((current - start) / 44100) * 1000;
			if (stop) stop = ((stop - start) / 44100) * 1000;
			LOG_INFO("[%p]: SET PARAMETER progress %d/%u %s", ctx, current, stop, p);
			success = ctx->cmd_cb(RAOP_PROGRESS, max(current, 0), stop);
		} else if (body && ((p = kd_lookup(headers, "Content-Type")) != NULL) && !strcasecmp(p, "application/x-dmap-tagged")) {
			struct metadata_s metadata;
			dmap_settings settings = {
				NULL, NULL, NULL, NULL,	NULL, NULL,	NULL, on_dmap_string, NULL,
				NULL
			};

			settings.ctx = &metadata;
			memset(&metadata, 0, sizeof(struct metadata_s));
			if (!dmap_parse(&settings, body, len)) {
                uint32_t timestamp = 0;
                // esphome-airplay: uint32_t is long on Xtensa
                if ((p = kd_lookup(headers, "RTP-Info")) != NULL) sscanf(p, "%*[^=]=%" SCNu32, &timestamp);
				LOG_INFO("[%p]: received metadata (ts: %" PRIu32 ")\n\tartist: %s\n\talbum:  %s\n\ttitle:  %s",
						 ctx, timestamp, metadata.artist ? metadata.artist : "", metadata.album ? metadata.album : "", 
                         metadata.title ? metadata.title : "");
                success = ctx->cmd_cb(RAOP_METADATA, metadata.artist, metadata.album, metadata.title, timestamp);
			}
			// esphome-airplay: a message that fails to parse may have allocated fields as well
			free_metadata(&metadata);
		} else if (body && ((p = kd_lookup(headers, "Content-Type")) != NULL) && strcasestr(p, "image/jpeg")) {			
            uint32_t timestamp = 0;
            // esphome-airplay: uint32_t is long on Xtensa
            if ((p = kd_lookup(headers, "RTP-Info")) != NULL) sscanf(p, "%*[^=]=%" SCNu32, &timestamp);
            LOG_INFO("[%p]: received JPEG image of %d bytes (ts:%" PRIu32 ")", ctx, len, timestamp);  // esphome-airplay: format            
			ctx->cmd_cb(RAOP_ARTWORK, body, len, timestamp);
		} else {
			char *dump = kd_dump(headers);
			LOG_INFO("Unhandled SET PARAMETER\n%s", dump);
			free(dump);
		}
	}

	// don't need to free "buf" because kd_lookup return a pointer, not a strdup
	kd_add(resp, "Audio-Jack-Status", "connected; type=analog");
	kd_add(resp, "CSeq", kd_lookup(headers, "CSeq"));

	if (success) {
		buf = http_send(sock, "RTSP/1.0 200 OK", resp);
	} else {
		buf = http_send(sock, "RTSP/1.0 503 ERROR", NULL);
		// esphome-airplay: rtsp_thread closes the socket when this returns false, instead of closing it twice
	}	

	if (strcmp(method, "OPTIONS")) {
		LOG_INFO("[%p]: responding:\n%s", ctx, buf ? buf : "<void>");
	}

	NFREE(body);
	NFREE(buf);
	kd_free(resp);
	kd_free(headers);

	return success;  // esphome-airplay: was always true
}

/*----------------------------------------------------------------------------*/
void cleanup_rtsp(raop_ctx_t *ctx, bool abort) {
	// first stop RTP process
	if (ctx->rtp) {
		rtp_end(ctx->rtp);
		ctx->rtp = NULL;
		if (abort) LOG_INFO("[%p]: RTP thread aborted", ctx);
	}

	NFREE(ctx->rtsp.aeskey);
	NFREE(ctx->rtsp.aesiv);
	NFREE(ctx->rtsp.fmtp);
}	

/*----------------------------------------------------------------------------*/
#ifndef WIN32
// esphome-airplay: random source for mbedtls 3.x RSA blinding
static int raop_rng(void *ctx, unsigned char *buf, size_t len) {
	esp_fill_random(buf, len);
	return 0;
}
#endif

/*----------------------------------------------------------------------------*/
static char *rsa_apply(unsigned char *input, int inlen, int *outlen, int mode)
{
	// esphome-airplay: the publicly known AirPort Express key (published since 2011); senders encrypt to it
	const static char super_secret_key[] =
	"-----BEGIN RSA PRIVATE KEY-----\n"
	"MIIEpQIBAAKCAQEA59dE8qLieItsH1WgjrcFRKj6eUWqi+bGLOX1HL3U3GhC/j0Qg90u3sG/1CUt\n"
	"wC5vOYvfDmFI6oSFXi5ELabWJmT2dKHzBJKa3k9ok+8t9ucRqMd6DZHJ2YCCLlDRKSKv6kDqnw4U\n"
	"wPdpOMXziC/AMj3Z/lUVX1G7WSHCAWKf1zNS1eLvqr+boEjXuBOitnZ/bDzPHrTOZz0Dew0uowxf\n"
	"/+sG+NCK3eQJVxqcaJ/vEHKIVd2M+5qL71yJQ+87X6oV3eaYvt3zWZYD6z5vYTcrtij2VZ9Zmni/\n"
	"UAaHqn9JdsBWLUEpVviYnhimNVvYFZeCXg/IdTQ+x4IRdiXNv5hEewIDAQABAoIBAQDl8Axy9XfW\n"
	"BLmkzkEiqoSwF0PsmVrPzH9KsnwLGH+QZlvjWd8SWYGN7u1507HvhF5N3drJoVU3O14nDY4TFQAa\n"
	"LlJ9VM35AApXaLyY1ERrN7u9ALKd2LUwYhM7Km539O4yUFYikE2nIPscEsA5ltpxOgUGCY7b7ez5\n"
	"NtD6nL1ZKauw7aNXmVAvmJTcuPxWmoktF3gDJKK2wxZuNGcJE0uFQEG4Z3BrWP7yoNuSK3dii2jm\n"
	"lpPHr0O/KnPQtzI3eguhe0TwUem/eYSdyzMyVx/YpwkzwtYL3sR5k0o9rKQLtvLzfAqdBxBurciz\n"
	"aaA/L0HIgAmOit1GJA2saMxTVPNhAoGBAPfgv1oeZxgxmotiCcMXFEQEWflzhWYTsXrhUIuz5jFu\n"
	"a39GLS99ZEErhLdrwj8rDDViRVJ5skOp9zFvlYAHs0xh92ji1E7V/ysnKBfsMrPkk5KSKPrnjndM\n"
	"oPdevWnVkgJ5jxFuNgxkOLMuG9i53B4yMvDTCRiIPMQ++N2iLDaRAoGBAO9v//mU8eVkQaoANf0Z\n"
	"oMjW8CN4xwWA2cSEIHkd9AfFkftuv8oyLDCG3ZAf0vrhrrtkrfa7ef+AUb69DNggq4mHQAYBp7L+\n"
	"k5DKzJrKuO0r+R0YbY9pZD1+/g9dVt91d6LQNepUE/yY2PP5CNoFmjedpLHMOPFdVgqDzDFxU8hL\n"
	"AoGBANDrr7xAJbqBjHVwIzQ4To9pb4BNeqDndk5Qe7fT3+/H1njGaC0/rXE0Qb7q5ySgnsCb3DvA\n"
	"cJyRM9SJ7OKlGt0FMSdJD5KG0XPIpAVNwgpXXH5MDJg09KHeh0kXo+QA6viFBi21y340NonnEfdf\n"
	"54PX4ZGS/Xac1UK+pLkBB+zRAoGAf0AY3H3qKS2lMEI4bzEFoHeK3G895pDaK3TFBVmD7fV0Zhov\n"
	"17fegFPMwOII8MisYm9ZfT2Z0s5Ro3s5rkt+nvLAdfC/PYPKzTLalpGSwomSNYJcB9HNMlmhkGzc\n"
	"1JnLYT4iyUyx6pcZBmCd8bD0iwY/FzcgNDaUmbX9+XDvRA0CgYEAkE7pIPlE71qvfJQgoA9em0gI\n"
	"LAuE4Pu13aKiJnfft7hIjbK+5kyb3TysZvoyDnb3HOKvInK7vXbKuU4ISgxB2bB3HcYzQMGsz1qJ\n"
	"2gG0N5hvJpzwwhbhXqFKA4zaaSrw622wDniAK5MlIE0tIAKKP4yxNGjoD2QYjhBGuhvkWKY=\n"
	"-----END RSA PRIVATE KEY-----";
#ifdef WIN32
	unsigned char *out;
	RSA *rsa;

	BIO *bmem = BIO_new_mem_buf(super_secret_key, -1);
	rsa = PEM_read_bio_RSAPrivateKey(bmem, NULL, NULL, NULL);
	BIO_free(bmem);

	out = malloc(RSA_size(rsa));
	switch (mode) {
		case RSA_MODE_AUTH:
			*outlen = RSA_private_encrypt(inlen, input, out, rsa,
										  RSA_PKCS1_PADDING);
			break;
		case RSA_MODE_KEY:
			*outlen = RSA_private_decrypt(inlen, input, out, rsa,
										  RSA_PKCS1_OAEP_PADDING);
			break;
	}

	RSA_free(rsa);

	return (char*) out;
#else
	mbedtls_pk_context pkctx;
	mbedtls_rsa_context *trsa;
	size_t olen;
	
	/*
	we should do entropy initialization & pass a rng function but this
	consumes a ton of stack and there is no security concern here. Anyway,
	mbedtls takes a lot of stack, unfortunately ...
	*/

	// esphome-airplay: mbedtls 3.x: key parsing and private-key operations take an RNG
	mbedtls_pk_init(&pkctx);
	if (mbedtls_pk_parse_key(&pkctx, (unsigned char *)super_secret_key,
		sizeof(super_secret_key), NULL, 0, raop_rng, NULL) != 0) {
		mbedtls_pk_free(&pkctx);
		*outlen = 0;
		return NULL;
	}

	uint8_t *outbuf = NULL;
	trsa = mbedtls_pk_rsa(pkctx);

	switch (mode) {
	// esphome-airplay: mbedtls 3.x: a PKCS#1 v1.5 signature over raw data is the old private-key encrypt
	case RSA_MODE_AUTH:
		mbedtls_rsa_set_padding(trsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE);
		outbuf = malloc(mbedtls_rsa_get_len(trsa));
		if (mbedtls_rsa_pkcs1_sign(trsa, raop_rng, NULL, MBEDTLS_MD_NONE, inlen, input, outbuf) != 0) NFREE(outbuf);
		*outlen = outbuf ? mbedtls_rsa_get_len(trsa) : 0;
		break;
	case RSA_MODE_KEY:
		// esphome-airplay: the decrypt reads a full key length of input
		if (inlen != (int) mbedtls_rsa_get_len(trsa)) {
			*outlen = 0;
			break;
		}
		mbedtls_rsa_set_padding(trsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1);
		outbuf = malloc(mbedtls_rsa_get_len(trsa));
		if (mbedtls_rsa_pkcs1_decrypt(trsa, raop_rng, NULL, &olen, input, outbuf, mbedtls_rsa_get_len(trsa)) != 0) NFREE(outbuf);
		*outlen = outbuf ? olen : 0;
		break;
	}

	mbedtls_pk_free(&pkctx);

	return (char*) outbuf;
#endif
}

#define DECODE_ERROR 0xffffffff

const static char base64_chars[] =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/*----------------------------------------------------------------------------*/
static int  base64_pad(char *src, char **padded)
{
	int n;

	n = strlen(src) + strlen(src) % 4;
	*padded = malloc(n + 1);
	memset(*padded, '=', n);
	memcpy(*padded, src, strlen(src));
	(*padded)[n] = '\0';

	return strlen(*padded);
}

/*----------------------------------------------------------------------------*/
static int pos(char c)
{
	const char *p;
	for (p = base64_chars; *p; p++)
	if (*p == c)
		return p - base64_chars;
	return -1;
}

/*----------------------------------------------------------------------------*/
static int base64_encode(const void *data, int size, char **str)
{
	char *s, *p;
	int i;
	int c;
	const unsigned char *q;

	p = s = (char *) malloc(size * 4 / 3 + 4);
	if (p == NULL) return -1;
	q = (const unsigned char *) data;
	i = 0;
	for (i = 0; i < size;) {
		c = q[i++];
		c *= 256;
		if (i < size) c += q[i];
		i++;
		c *= 256;
		if (i < size) c += q[i];
		i++;
		p[0] = base64_chars[(c & 0x00fc0000) >> 18];
		p[1] = base64_chars[(c & 0x0003f000) >> 12];
		p[2] = base64_chars[(c & 0x00000fc0) >> 6];
		p[3] = base64_chars[(c & 0x0000003f) >> 0];
		if (i > size) p[3] = '=';
		if (i > size + 1) p[2] = '=';
		p += 4;
	}
	*p = 0;
	*str = s;
	return strlen(s);
}

/*----------------------------------------------------------------------------*/
static unsigned int token_decode(const char *token)
{
	int i;
	unsigned int val = 0;
	int marker = 0;
	if (strlen(token) < 4)
	return DECODE_ERROR;
	for (i = 0; i < 4; i++) {
	val *= 64;
	if (token[i] == '=')
		marker++;
	else if (marker > 0)
		return DECODE_ERROR;
	else
		val += pos(token[i]);
	}
	if (marker > 2)
	return DECODE_ERROR;
	return (marker << 24) | val;
}

/*----------------------------------------------------------------------------*/
static int base64_decode(const char *str, void *data)
{
	const char *p;
	unsigned char *q;

	q = data;
	for (p = str; *p && (*p == '=' || strchr(base64_chars, *p)); p += 4) {
	unsigned int val = token_decode(p);
	unsigned int marker = (val >> 24) & 0xff;
	if (val == DECODE_ERROR)
		return -1;
	*q++ = (val >> 16) & 0xff;
	if (marker < 2)
		*q++ = (val >> 8) & 0xff;
	if (marker < 1)
		*q++ = val & 0xff;
	}
	return q - (unsigned char *) data;
}

/*----------------------------------------------------------------------------*/
static void on_dmap_string(void *ctx, const char *code, const char *name, const char *buf, size_t len) {
	struct metadata_s *metadata = (struct metadata_s *) ctx;
    // to gain space, most of the code have been removed from dmap_parser.c (define DMAP_FULL
	// esphome-airplay: a repeated field replaces the earlier one instead of leaking it
	if (!strcasecmp(code, "asar")) { NFREE(metadata->artist); metadata->artist = strndup(buf, len); }
	else if (!strcasecmp(code, "asal")) { NFREE(metadata->album); metadata->album = strndup(buf, len); }
	else if (!strcasecmp(code, "minm")) { NFREE(metadata->title); metadata->title = strndup(buf, len); }
}

