#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#include <re.h>
#include <avs.h>
#include <avs_wcall.h>

#define INFINITE (-1)

struct sftloader {
	bool running;
	
	char *convid;
	char *sft_url;
	char *sfts_all;
	char *users_cfg;
	char *rec_file;         /* -D: mosaic Y4M of decoded video */
	bool is_federating;
	uint32_t ncalls;
	uint32_t nusers;
	uint32_t clientno;
	uint32_t tmo;
	uint32_t duration;
	bool use_video;
	bool verify_video;
	bool dtls_pqc;
	char *turn;             /* -T: relay-only via this TURN server */
	enum {P2P_OFF = 0, P2P_CALL, P2P_ANSWER} p2p; /* -2 */
	char *ext_peers;        /* -X: conference members outside, raw arg */
	FILE *p2p_out;          /* -2/-X: outgoing messages (fd 3) */
	char *audio_play;       /* -a: send this PCM file as audio */
	char *audio_rec;        /* -A: write received audio to this file */
	struct mbuf *p2p_in;    /* -2/-X: partial incoming line (stdin) */
	bool video_octo;
	uint32_t max_vstreams; /* video streams requested per receiver */
	uint32_t rotate_ms;    /* rotate requested streams, 0: off */
	uint32_t nusers_created;
	uint32_t video_sync_ms; /* start all video at t0 + this, 0: off */
	double min_fps;         /* fail pairs below this fps, 0: off */
	uint64_t t0;
	struct tmr tmr;
	struct tmr tmr_vreport;
	struct list userl;
	struct dnsc *dnsc;

	FILE *logfp;
};

#define VP_MAX 32
#define VP_ID_LEN 128

struct sft_user {
	WUSER_HANDLE wuser;
	char *userid;
	char *clientid;
	char *convid;

	/* Per-user SFT config, sent in CONFIG updates.
	 * Defaults to the global -s/-S/-f values, can be
	 * overridden per user with -C <users.json>.
	 */
	char *sft_url;   /* "url[|username|credential]" */
	char *sfts_all;  /* comma separated list of urls */
	bool is_federating;
	int answer_ms;   /* <0: random 2-12s */
	uint32_t duration; /* ms per call, 0: until the end */

	/* Other participants that send video, sorted by user/client id,
	 * and the rotation offset into it for tile switching (-W/-R).
	 */
	struct {
		char userid[VP_MAX][VP_ID_LEN];
		char clientid[VP_MAX][VP_ID_LEN];
		uint32_t n;
		uint32_t rot;
	} vpeers;

	struct dnsc *dnsc;
	struct http_cli *httpc;

	struct {
		struct tmr t;
		struct tmr duration;
		struct tmr video;
		struct tmr rotate;
	} tmr;

	int ncalls;
	int video_state;
	bool done;       /* no more calls expected for this user */
	
	struct le le;
};

struct c3_req_ctx {
	//WUSER_HANDLE wuser;
	struct sft_user *su;
	void *arg;
	struct mbuf *mb_body;
	struct http_req *http_req;
};

void test_capturer_init(void);
void test_capturer_start_dynamic(uint32_t w, uint32_t h, uint32_t fps);
void test_capturer_start_head(uint32_t w, uint32_t h, uint32_t fps);
void test_capturer_stop(void);
void test_capturer_stamp_id(struct avs_vidframe *frame, uint16_t id);
int32_t test_capturer_read_id(const struct avs_vidframe *frame);

/*
 * Video verification (-V): every user stamps its index into the video it
 * sends; for every decoded frame the receiver checks that the stamp
 * matches the user/client AVS attributes the stream to.
 *
 * The tables are filled before the call starts and only read from the
 * media threads, so they are fixed size and not freed until the
 * capturer has stopped.
 */
#define VID_ID_LEN 128
#define VID_REPORT_MS 5000
/* Frame rate is measured from this long after a pair's first frame, so
 * the encoder's ramp-up after video start does not count.
 */
#define VID_WARMUP_MS 3000
/* Gaps between ok frames longer than this are printed as VIDEO_GAP */
#define VID_GAP_MS 500

struct vid_peer {
	char userid[VID_ID_LEN];
	char clientid[VID_ID_LEN];
};

struct vid_rx {
	uint32_t frames;     /* decoded frames */
	uint32_t ok;         /* stamp matches attributed sender */
	uint32_t wrong;      /* stamp is another user's */
	uint32_t unreadable; /* no valid stamp */
	int32_t  wrong_id;   /* last wrong stamp seen */

	/* Frame rate of correctly stamped frames, after the warm-up */
	uint64_t first_ms;    /* first ok frame */
	uint64_t meas_ms;     /* first ok frame after the warm-up */
	uint64_t last_ms;     /* last ok frame */
	uint32_t meas_frames; /* ok frames since meas_ms */
	uint32_t max_gap_ms;  /* longest gap between ok frames since meas_ms */
};

static struct {
	pthread_mutex_t lock;
	uint32_t n;
	struct vid_peer *peers;  /* [n] */
	struct vid_rx *rx;       /* [n * n], rx[recv * n + send] */
	uint32_t *unknown;       /* [n], frames from unknown senders */
} g_vid = {PTHREAD_MUTEX_INITIALIZER, 0, NULL, NULL, NULL};

static struct sftloader *sftloader = NULL;

/* ms since sftloader started, the time base for EVENT and VIDEO_GAP */
static uint64_t t_rel(uint64_t now)
{
	return now - sftloader->t0;
}

static void user_event(const struct sft_user *su, const char *what)
{
	re_printf("EVENT t=%llu user=%s.%s %s\n",
		  (unsigned long long)t_rel(tmr_jiffies()),
		  su->userid, su->clientid, what);
}
#if 0
const static char fake_userid[] = "aaaaaaaa-aaaa-aaaa-aaaa-aaaaaaaaaaaa";
const static char fake_clientid[] = "aaaaaaaaaaaaaaaa";
const static char fake_secret[] = "ZG9udGxvb2tkb250bG9vaw==";
#endif

static void ctx_destructor(void *arg)
{
	struct c3_req_ctx *ctx = arg;

	mem_deref(ctx->mb_body);
	mem_deref(ctx->http_req);
}


static void su_destructor(void *arg)
{
	struct sft_user *su = arg;

	tmr_cancel(&su->tmr.t);
	tmr_cancel(&su->tmr.duration);
	tmr_cancel(&su->tmr.video);
	tmr_cancel(&su->tmr.rotate);
	
	mem_deref(su->userid);
	mem_deref(su->clientid);
	mem_deref(su->convid);
	mem_deref(su->sft_url);
	mem_deref(su->sfts_all);

	wcall_destroy(su->wuser);

	mem_deref(su->dnsc);
	mem_deref(su->httpc);

}


static void ready_handler(int version, void *arg)
{
	struct sft_user *su = arg;
	
	re_printf("ready_handler: version=%d su=%p(%s / %s)\n",
	       version, su, su->userid, su->clientid);
}

static int send_handler(void *ctx, const char *convid,
			const char *userid_self, const char *clientid_self,
			const char *targets /*optional*/,
			const char *unused /*optional*/,
			const uint8_t *data, size_t len,
			int transient /*bool*/,
			int my_clients_only /*bool*/,
			void *arg)
{
	struct sft_user *su = arg;
	struct le *le;
	
	
	re_printf("su: %p send_handler: %s / %s\n"
		  "JSON=%b\n", su, userid_self, clientid_self, data, len);

	/* -2/-X: peers outside this process; the harness relays
	 * one message per line: userid TAB clientid TAB message.
	 * -X: the users in this process still get it in-process.
	 */
	if (sftloader->p2p_out) {
		if (memchr(data, '\n', len)) {
			warning("send_handler: message has a newline\n");
			return EPROTO;
		}
		re_fprintf(sftloader->p2p_out, "%s\t%s\t%b\n",
			   userid_self, clientid_self, data, len);
		fflush(sftloader->p2p_out);
		if (sftloader->p2p)
			return 0;
	}

	LIST_FOREACH(&sftloader->userl, le) {
		struct sft_user *uu = le->data;

		if (uu->wuser == su->wuser)
			continue;

		wcall_recv_msg(uu->wuser,
			       data, len,
			       0, 0,
			       convid,
			       userid_self, clientid_self,
			       WCALL_CONV_TYPE_CONFERENCE_MLS,
			       0);
	}
	
	return 0;
}

static int sl_dns_init(struct dnsc **dnscp)
{
	struct sa nsv[16];
	uint32_t nsn, i;
	int err;

	nsn = ARRAY_SIZE(nsv);

	err = dns_srv_get(NULL, 0, nsv, &nsn);
	if (err) {
		re_printf("dns srv get: %m\n", err);
		goto out;
	}

	err = dnsc_alloc(dnscp, NULL, nsv, nsn);
	if (err) {
		re_printf("dnsc alloc: %m\n", err);
		goto out;
	}

	re_printf("engine: DNS Servers: (%u)\n", nsn);
	for (i=0; i<nsn; i++) {
		re_printf("    %J\n", &nsv[i]);
	}

 out:
	return err;
}


static int sft_data_handler(const uint8_t *buf, size_t size,
			    const struct http_msg *msg, void *arg)
{
	struct c3_req_ctx *c3ctx = arg;
	bool chunked;
	int err = 0;

	chunked = http_msg_hdr_has_value(msg, HTTP_HDR_TRANSFER_ENCODING,
					 "chunked");
	if (!c3ctx->mb_body) {
		c3ctx->mb_body = mbuf_alloc(1024);
		if (!c3ctx->mb_body) {
			err = ENOMEM;
			goto out;
		}
	}

	(void)chunked;

	/* append data to the body-buffer */
	err = mbuf_write_mem(c3ctx->mb_body, buf, size);
	if (err)
		return err;


 out:
	return err;
}


static void sft_resp_handler(int err, const struct http_msg *msg,
			     void *arg)
{
	struct c3_req_ctx *c3ctx = arg;
	struct sft_user *su = c3ctx->su;
	const uint8_t *buf = NULL;
	int sz = 0;

#if 1
	debug("sft_resp: su=%p err=%d %d bytes\n",
	      su, err, c3ctx->mb_body ? (int)c3ctx->mb_body->end : 0);
#endif
	
	if (err == ECONNABORTED)
		goto error;

	if (c3ctx->mb_body) {
		mbuf_write_u8(c3ctx->mb_body, 0);
		c3ctx->mb_body->pos = 0;

		buf = mbuf_buf(c3ctx->mb_body);
		sz = mbuf_get_left(c3ctx->mb_body);
	}

	if (buf) {
		re_printf("sft_resp: msg %s\n", buf);
		if (buf[0] == '<') {
			uint8_t *c = (uint8_t*)strstr((char*)buf, "<title>");
			int errcode = 0;

			if (c) {
				c += 7;
				while (c - buf < sz && *c >= '0' && *c <= '9') {
					errcode *= 10;
					errcode += *c - '0';
					c++;
				}

				warning("sft_resp_handler: su=%p HTML error code %d\n", su, errcode);
			}
		}
	}

	wcall_sft_resp(su->wuser, err,
		       buf, sz,
		       c3ctx->arg);
 error:
	mem_deref(c3ctx);
}


static int sft_handler(void *ctx, const char *url,
		       const uint8_t *data, size_t len,
		       void *arg)
{
	struct sft_user *su = arg;
	struct c3_req_ctx *c3ctx;
	int err = 0;

	c3ctx = mem_zalloc(sizeof(*c3ctx), ctx_destructor);
	if (!c3ctx)
		return ENOMEM;
	c3ctx->arg = ctx;
	c3ctx->su = su;

	if (!su->httpc) {
		err = http_client_alloc(&su->httpc,
					sftloader->dnsc);
		if (err) {
			re_printf("http_client_alloc failed: %m.\n", err);
			goto out;
		}
	}

#if 1
	debug("sft_req: su=%p %d bytes\n", su, len);
#endif
	
	err = http_request(&c3ctx->http_req,
			   su->httpc,
			   "POST", url,
			   sft_resp_handler, sft_data_handler, c3ctx, 
			   "Accept: application/json\r\n"
			   "Content-Type: application/json\r\n"
			   "Content-Length: %zu\r\n"
			   "User-Agent: sftloader\r\n"
			   "\r\n"
			   "%b",
			   len, data, len);
	if (err) {
		re_printf("su(%p): sft_handler failed to send request: %m\n",
		       su, err);
	}

out:
	if (err) {
		mem_deref(c3ctx);
	}

	return err;
	
}

static void end_timeout(void *arg);



static void answer_timeout(void *arg)
{
	struct sft_user *su = arg;
	int call_type = sftloader->use_video ? WCALL_CALL_TYPE_VIDEO
	                                     : WCALL_CALL_TYPE_NORMAL;
	
	user_event(su, "join");
	wcall_answer(su->wuser, su->convid, call_type, true);
	if (su->duration)
		tmr_start(&su->tmr.duration, su->duration, end_timeout, su);
}

static void answer_call(struct sft_user *su)
{	
	int tmo;

	if (su->answer_ms >= 0)
		tmo = su->answer_ms;
	else
		tmo = (rand_u32() % 10000) + 2000;

	tmr_start(&su->tmr.t, tmo, answer_timeout, su);
}

static void incoming_handler(const char *convid, uint32_t msg_time,
			     const char *userid, const char *clientid,
			     int video_call /*bool*/,
			     int should_ring /*bool*/,
			     int conv_type, /*WCALL_CONV_TYPE...*/
			     void *arg)
{
	struct sft_user *su = arg;
	
	re_printf("incoming_handler: su=%p convid=%s\n", su, convid);

	su->convid = mem_deref(su->convid);
	str_dup(&su->convid, convid);

	answer_call(su);
}


static bool has_calls(void)
{
	bool has_calls = false;
	struct le *le = sftloader->userl.head;
	
	while(le && !has_calls) {
		struct sft_user *su = le->data;
		
		le = le->next;
		has_calls = wcall_get_state(su->wuser, su->convid) != WCALL_STATE_NONE;
	}

	return has_calls;
}

static bool all_users_done(void)
{
	struct le *le;

	LIST_FOREACH(&sftloader->userl, le) {
		struct sft_user *su = le->data;

		if (!su->done)
			return false;
	}

	return true;
}

static void close_handler(int reason,
			  const char *convid,
			  uint32_t msg_time,
			  const char *userid,
			  const char *clientid,
			  void *arg)
{
	struct sft_user *su = arg;

	re_printf("close_handler(%p) closed reason=%d\n", su, reason);
	user_event(su, "closed");

	tmr_cancel(&su->tmr.rotate);
	su->vpeers.n = 0;

	if (!sftloader->running) {
		if (!has_calls()) {
			re_cancel();
		}
		return;
	}
	
	if (su->ncalls > 0)
		--su->ncalls;
	
	if (su->ncalls == INFINITE || su->ncalls > 0) {
		re_printf("close_handler(%p): answering\n", su);
		answer_call(su);
	}
	else {
		/* Leaving a conference that others are still in gives
		 * STILL_ONGOING, not NORMAL, so accept any reason here
		 * and stop once every user is done.
		 */
		su->done = true;
		if (all_users_done()) {
			re_printf("close_handler(%p): all users done, "
				  "ending\n", su);
			re_cancel();
		}
	}
}

/* Append one SFT entry to jarr. spec is "url[|username|credential]" */
static int add_sft_entry(struct json_object *jarr, const char *spec)
{
	struct json_object *jsft;
	struct json_object *jurls;
	char *url = NULL;
	char *user = NULL;
	char *cred = NULL;
	int err;

	err = str_dup(&url, spec);
	if (err)
		return err;

	user = strchr(url, '|');
	if (user) {
		*user++ = 0;
		cred = strchr(user, '|');
		if (cred)
			*cred++ = 0;
	}

	jsft = jzon_alloc_object();
	jurls = json_object_new_array();
	if (!jsft || !jurls) {
		mem_deref(jsft);
		mem_deref(jurls);
		err = ENOMEM;
		goto out;
	}

	json_object_array_add(jurls, json_object_new_string(url));
	json_object_object_add(jsft, "urls", jurls);
	if (user && *user)
		json_object_object_add(jsft, "username",
				       json_object_new_string(user));
	if (cred && *cred)
		json_object_object_add(jsft, "credential",
				       json_object_new_string(cred));

	json_object_array_add(jarr, jsft);

 out:
	mem_deref(url);
	return err;
}

static void cfg_timeout(void *arg)
{
	struct sft_user *su = arg;
	struct json_object *jobj = NULL;
	struct json_object *jsfts;
	struct json_object *jsfts_all;
	char *json_str = NULL;
	char *sfts_all = NULL;
	char *surl;
	char *at;
	int err = 0;

	re_printf("cfg_handler: su: %p(%s) URL=%s ALL=%s federating=%d\n",
		  su, su->userid, su->sft_url, su->sfts_all,
		  su->is_federating);

	/* NOTE: jzon copies a child object when it is added to its
	 * container (and releases the original), so the arrays must
	 * be complete before they are added to jobj.
	 */
	jobj = jzon_alloc_object();
	jsfts = json_object_new_array();
	jsfts_all = json_object_new_array();
	if (!jobj || !jsfts || !jsfts_all) {
		err = ENOMEM;
		goto out;
	}

	if (su->sft_url) {
		err = add_sft_entry(jsfts, su->sft_url);
		if (err)
			goto out;
	}

	/* If no explicit list of all SFTs, use the SFT url */
	if (su->sfts_all) {
		err = str_dup(&sfts_all, su->sfts_all);
	}
	else if (su->sft_url) {
		err = str_dup(&sfts_all, su->sft_url);
		if (!err) {
			char *p = strchr(sfts_all, '|');
			if (p)
				*p = 0;
		}
	}
	if (err)
		goto out;

	if (sfts_all) {
		surl = strtok_r(sfts_all, ",", &at);
		while (surl) {
			err = add_sft_entry(jsfts_all, surl);
			if (err)
				goto out;
			surl = strtok_r(NULL, ",", &at);
		}
	}

	if (sftloader->turn) {
		struct json_object *jturns = json_object_new_array();

		if (!jturns) {
			err = ENOMEM;
			goto out;
		}
		err = add_sft_entry(jturns, sftloader->turn);
		if (err) {
			mem_deref(jturns);
			goto out;
		}
		json_object_object_add(jobj, "ice_servers", jturns);
	}

	/* -2 (P2P) has no SFT; AVS rejects empty SFT lists */
	if (!sftloader->p2p) {
		json_object_object_add(jobj, "sft_servers", jsfts);
		json_object_object_add(jobj, "sft_servers_all", jsfts_all);
		jsfts = jsfts_all = NULL;
	}
	json_object_object_add(jobj, "is_federating",
			       json_object_new_boolean(su->is_federating));

	err = jzon_encode(&json_str, jobj);

 out:
	if (err)
		warning("cfg_timeout: su=%p failed to build config: %m\n",
			su, err);

	mem_deref(jsfts);
	mem_deref(jsfts_all);

	re_printf("config_update json_str=%s\n", json_str);
	wcall_config_update(su->wuser, err, json_str);

	mem_deref(sfts_all);
	mem_deref(jobj);
	mem_deref(json_str);
}

static int cfg_handler(WUSER_HANDLE wuser, void *arg)
{
	struct sft_user *su = arg;
	
	tmr_start(&su->tmr.t, 1, cfg_timeout, su);

	return 0;
}

#if 0
static void create_confstart(char *buf, size_t *blen)
{
	memset(buf, 0, *blen);

	if (sftloader->start_url)
		snprintf(buf, *blen, "{\"version\":\"3.0\",\"type\":\"CONFSTART\",\"sessid\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"src_userid\":\"%s\",\"src_clientid\":\"%s\",\"resp\":false,\"sft_url\":\"%s\",\"secret\":\"%s\",\"timestamp\":\"1\",\"seqno\":\"1\",\"sfts\":[\"%s\",\"%s\"],\"props\":{\"videosend\":\"%s\"}}",
			 fake_userid,
			 fake_clientid,
			 sftloader->start_url,
			 fake_secret,
			 sftloader->start_url,
			 sftloader->sft_url,
			 sftloader->use_video ? "true" : "false");
	else
		snprintf(buf, *blen, "{\"version\":\"3.0\",\"type\":\"CONFSTART\",\"sessid\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\",\"src_userid\":\"%s\",\"src_clientid\":\"%s\",\"resp\":false,\"sft_url\":\"%s\",\"secret\":\"%s\",\"timestamp\":\"1\",\"seqno\":\"1\",\"sfts\":[\"%s\"],\"props\":{\"videosend\":\"%s\"}}",
			 fake_userid,
			 fake_clientid,
			 sftloader->sft_url,
			 fake_secret,
			 sftloader->sft_url,
			 sftloader->use_video ? "true" : "false");
	*blen = strlen(buf);
	re_printf("confstart=%s\n", buf);
}
#endif

static void req_clients_handler(WUSER_HANDLE wuser,
				const char *convid, void *arg)
{
	struct sft_user *su = arg;
	struct le *le;
	
	struct json_object *jobj;
	struct json_object *jclients;
	char *json;

	jclients = json_object_new_array();
	
	LIST_FOREACH(&sftloader->userl, le) {
		struct sft_user *uu = le->data;
		struct json_object *jcli;
		uint32_t c;

		for (c = 0; c < 10; c++) {
			char cid[ECONN_ID_LEN];

			snprintf(cid, ECONN_ID_LEN, "%04u", c);
			jcli = jzon_alloc_object();

			jzon_add_str(jcli, "userid", "%s", uu->userid);
			jzon_add_str(jcli, "clientid", "%s", cid);
			jzon_add_bool(jcli, "in_subconv", true);

			json_object_array_add(jclients, jcli);
		}
	}

	/* -X: userid:clientid,... */
	if (sftloader->ext_peers) {
		char *peers = NULL;
		char *at = NULL;
		char *p;

		str_dup(&peers, sftloader->ext_peers);
		for (p = peers ? strtok_r(peers, ",", &at) : NULL; p;
		     p = strtok_r(NULL, ",", &at)) {
			struct json_object *jcli;
			char *cid = strchr(p, ':');

			if (!cid)
				continue;
			*cid++ = '\0';
			jcli = jzon_alloc_object();
			jzon_add_str(jcli, "userid", "%s", p);
			jzon_add_str(jcli, "clientid", "%s", cid);
			jzon_add_bool(jcli, "in_subconv", true);
			json_object_array_add(jclients, jcli);
		}
		mem_deref(peers);
	}

	jobj = jzon_alloc_object();
	json_object_object_add(jobj, "clients", jclients);
	jzon_encode(&json, jobj);

	wcall_set_epoch_info(su->wuser,
			     convid,
			     1,
			     json,
			     "c3VwZXJzZWNyZXRrZXkwMA==");

	mem_deref(jobj);
	mem_deref(json);
}

/* AVS resets the call keys when a user leaves and asks for a new epoch
 * when it joins again. Every user has the same fixed key, so set the
 * same epoch info as on the first join, or a rejoined user can't
 * encrypt or decrypt any media.
 */
static void req_new_epoch_handler(WUSER_HANDLE wuser,
				  const char *convid, void *arg)
{
	req_clients_handler(wuser, convid, arg);
}

static void video_timeout(void *arg)
{
	struct sft_user *su = arg;
	uint64_t tmo;

	(void)tmo;

	re_printf("video_timeout: su=%p use_video=%d\n", su, sftloader->use_video);

	if (!sftloader->use_video)
		return;

	wcall_set_video_send_state(su->wuser, su->convid, su->video_state);
	if (su->video_state == WCALL_VIDEO_STATE_STARTED) {
		user_event(su, "video_on");
		su->video_state = WCALL_VIDEO_STATE_STOPPED;
		/* If only enabling video once keep the return, otherwise remove */
		return;
	}
	else {
		su->video_state = WCALL_VIDEO_STATE_STARTED;
	}
#if 1
	tmo = rand_u32() % 5000;
	tmo += 2000;
	if (sftloader->video_sync_ms) {
		/* Same start for every sender, so their encoders' frame
		 * ids (which start at 0) stay close to each other.
		 */
		uint64_t at = sftloader->t0 + sftloader->video_sync_ms;
		uint64_t now = tmr_jiffies();

		if (now >= at) {
			re_printf("video_timeout: user %s.%s joined after "
				  "the synced video start\n",
				  su->userid, su->clientid);
			tmo = 0;
		}
		else {
			tmo = at - now;
		}
	}
	tmr_start(&su->tmr.video, tmo, video_timeout, su);
#endif
}

static void estab_handler(const char *convid,
			  const char *userid,
			  const char *clientid,
			  void *arg)
{
	struct sft_user *su = arg;

	re_printf("estab_handler: su=%p\n", su);
	user_event(su, "estab");

	video_timeout(su);
}

static int vpeer_cmp(const void *a, const void *b)
{
	return strcmp((const char *)a, (const char *)b);
}

/* Request video from at most max_vstreams of the participants that send
 * video, starting at the rotation offset. With fewer streams than video
 * senders, changing the offset makes the SFT hand a stream (tile) to a
 * different source.
 */
static void request_vstreams(struct sft_user *su)
{
	struct json_object *robj = NULL;
	struct json_object *rclients;
	char *json_str = NULL;
	uint32_t i, n;
	char sel[512] = "";
	size_t pos = 0;

	if (su->vpeers.n == 0)
		return;

	n = min(su->vpeers.n, sftloader->max_vstreams);

	robj = jzon_alloc_object();
	rclients = json_object_new_array();
	for (i = 0; i < n; ++i) {
		uint32_t k = (su->vpeers.rot + i) % su->vpeers.n;
		struct json_object *rcli = jzon_alloc_object();

		jzon_add_str(rcli, "userid", "%s", su->vpeers.userid[k]);
		jzon_add_str(rcli, "clientid", "%s", su->vpeers.clientid[k]);
		json_object_array_add(rclients, rcli);

		if (pos < sizeof(sel))
			pos += re_snprintf(sel + pos, sizeof(sel) - pos,
					   "%s%s", i ? "," : "",
					   su->vpeers.userid[k]);
	}
	jzon_add_str(robj, "convid", "%s", su->convid);
	json_object_object_add(robj, "clients", rclients);

	jzon_encode(&json_str, robj);
	if (json_str) {
		if (sftloader->rotate_ms) {
			re_printf("TILES user=%s.%s streams=[%s]\n",
				  su->userid, su->clientid, sel);
		}
		wcall_request_video_streams(su->wuser, su->convid, 0,
					    json_str);
	}

	mem_deref(robj);
	mem_deref(json_str);
}

static void rotate_timeout(void *arg)
{
	struct sft_user *su = arg;

	su->vpeers.rot++;
	request_vstreams(su);

	tmr_start(&su->tmr.rotate, sftloader->rotate_ms, rotate_timeout, su);
}

static void participant_changed_handler(const char *convid,
					const char *mjson,
					void *arg)
{
	struct sft_user *su = arg;
	struct json_object *jobj = NULL;
	struct json_object *jclients = NULL;
	size_t i, nclients = 0;
	uint32_t n = 0;
	int err = 0;

	size_t jlen = strlen(mjson);
	err = jzon_decode(&jobj, mjson, jlen);
	if (err)
		goto out;

	err = jzon_array(&jclients, jobj, "members");
	if (err)
		goto out;

	if (!jzon_is_array(jclients))
		goto out;

	nclients = json_object_array_length(jclients);

	for (i = 0; i < nclients && n < VP_MAX; ++i) {
		const char *uid, *cid;
		struct json_object *jcli;
		int32_t vstate;

		jcli = json_object_array_get_idx(jclients, i);
		if (!jcli)
			goto out;

		err = jzon_int(&vstate, jcli, "vrecv");
		if (err)
			goto out;

		uid = jzon_str(jcli, "userid");
		cid = jzon_str(jcli, "clientid");
		if (!uid || !cid)
			continue;
		if (vstate != WCALL_VIDEO_STATE_STARTED)
			continue;
		if (streq(su->userid, uid) && streq(su->clientid, cid))
			continue;

		re_snprintf(su->vpeers.userid[n], VP_ID_LEN, "%s", uid);
		re_snprintf(su->vpeers.clientid[n], VP_ID_LEN, "%s", cid);
		++n;
	}
	su->vpeers.n = n;

	if (n == 0)
		goto out;

	/* Stable order, so rotation walks every sender in turn */
	if (n > 1) {
		char keys[VP_MAX][2 * VP_ID_LEN];
		char uids[VP_MAX][VP_ID_LEN];
		char cids[VP_MAX][VP_ID_LEN];
		uint32_t k;

		for (k = 0; k < n; ++k) {
			re_snprintf(keys[k], sizeof(keys[k]), "%s.%s.%u",
				    su->vpeers.userid[k],
				    su->vpeers.clientid[k], k);
		}
		qsort(keys, n, sizeof(keys[0]), vpeer_cmp);
		memcpy(uids, su->vpeers.userid, sizeof(uids));
		memcpy(cids, su->vpeers.clientid, sizeof(cids));
		for (k = 0; k < n; ++k) {
			const char *dot = strrchr(keys[k], '.');
			uint32_t ix = (uint32_t)atoi(dot + 1);

			str_ncpy(su->vpeers.userid[k], uids[ix], VP_ID_LEN);
			str_ncpy(su->vpeers.clientid[k], cids[ix], VP_ID_LEN);
		}
	}

	request_vstreams(su);

	if (sftloader->rotate_ms && !tmr_isrunning(&su->tmr.rotate)) {
		tmr_start(&su->tmr.rotate, sftloader->rotate_ms,
			  rotate_timeout, su);
	}
out:
	mem_deref(jobj);
}

static void quality_handler(const char *convid,
			    const char *userid,
			    const char *clientid,
			    const char* quality_info,
			    void *arg)
{
	struct sft_user *su = arg;

	(void)su;
	
	re_printf("quality_handler: %s[%s.%s] quality: %s\n",
		  convid, su->userid, su->clientid, quality_info);
}


static int vid_peer_index(const char *userid, const char *clientid)
{
	uint32_t i;

	if (!userid || !clientid)
		return -1;

	for (i = 0; i < g_vid.n; ++i) {
		if (0 == str_casecmp(g_vid.peers[i].userid, userid) &&
		    streq(g_vid.peers[i].clientid, clientid))
			return (int)i;
	}

	return -1;
}

/*
 * Recording (-D <file>), for demos: one mosaic Y4M of what every user
 * decoded. Row = receiver, column = sender, diagonal = the user's own
 * stamped outgoing video. Tile border: green = stamp matches the sender,
 * red = another user's stamp, yellow = unreadable stamp, grey = no video
 * for over a second, white = own video.
 */
/* Tile size: 640x480 for up to 2 users, else 320x240 */
#define REC_FPS 15
#define REC_BORDER 4
#define REC_STALE_MS 1000
#define REC_TILE_SZ ((size_t)g_rec.tw * g_rec.th * 3 / 2)
/* Keep a red border this long after a wrong frame, so it can be seen */
#define REC_WRONG_HOLD_MS 1500

enum rec_state {REC_NONE = 0, REC_OK, REC_WRONG, REC_UNREADABLE, REC_SELF};

static struct {
	pthread_mutex_t lock;
	FILE *fp;
	uint32_t n;
	uint32_t tw, th;    /* tile size */
	uint8_t *tiles;     /* [n * n] I420, g_rec.tw x g_rec.th */
	uint8_t *state;     /* [n * n] enum rec_state */
	uint64_t *upd_ms;   /* [n * n] last update */
	uint64_t *wrong_ms; /* [n * n] last wrong frame */
	uint8_t *out;       /* mosaic frame */
	uint64_t start_ms;
	uint32_t nframes;
	struct tmr tmr;
} g_rec = {.lock = PTHREAD_MUTEX_INITIALIZER};

static void rec_scale(uint8_t *dst, const struct avs_vidframe *f)
{
	const int tw = (int)g_rec.tw, th = (int)g_rec.th;
	uint8_t *du = dst + tw * th;
	uint8_t *dv = du + tw * th / 4;
	int cw = (f->w + 1) / 2, ch = (f->h + 1) / 2;
	int x, y;

	for (y = 0; y < th; y++) {
		const uint8_t *s = f->y + (size_t)(y * f->h / th) * f->ys;

		for (x = 0; x < tw; x++)
			dst[y * tw + x] = s[x * f->w / tw];
	}
	for (y = 0; y < th / 2; y++) {
		size_t sy = (size_t)(y * ch / (th / 2));
		const uint8_t *su = f->u + sy * f->us;
		const uint8_t *sv = f->v + sy * f->vs;

		for (x = 0; x < tw / 2; x++) {
			int sx = x * cw / (tw / 2);

			du[y * tw / 2 + x] = su[sx];
			dv[y * tw / 2 + x] = sv[sx];
		}
	}
}

/* Called from the capture and render threads */
static void rec_put(int ridx, int sidx, const struct avs_vidframe *f,
		    enum rec_state st)
{
	size_t t;

	if (ridx < 0 || sidx < 0 || !f || f->type != AVS_VIDFRAME_I420 ||
	    f->w < 2 || f->h < 2)
		return;

	pthread_mutex_lock(&g_rec.lock);
	if (g_rec.fp && (uint32_t)ridx < g_rec.n && (uint32_t)sidx < g_rec.n) {
		t = (size_t)ridx * g_rec.n + (size_t)sidx;
		rec_scale(g_rec.tiles + t * REC_TILE_SZ, f);
		g_rec.state[t] = (uint8_t)st;
		g_rec.upd_ms[t] = tmr_jiffies();
		if (st == REC_WRONG)
			g_rec.wrong_ms[t] = g_rec.upd_ms[t];
	}
	pthread_mutex_unlock(&g_rec.lock);
}

static void rec_fill(uint8_t *plane, uint32_t stride, uint32_t x0,
		     uint32_t y0, uint32_t w, uint32_t h, uint8_t v)
{
	uint32_t y;

	for (y = y0; y < y0 + h; y++)
		memset(plane + (size_t)y * stride + x0, v, w);
}

static void rec_rect(uint32_t x0, uint32_t y0, uint32_t w, uint32_t h,
		     const uint8_t yuv[3])
{
	uint32_t W = g_rec.n * g_rec.tw, H = g_rec.n * g_rec.th;
	uint8_t *py = g_rec.out;
	uint8_t *pu = py + (size_t)W * H;
	uint8_t *pv = pu + (size_t)W * H / 4;

	rec_fill(py, W, x0, y0, w, h, yuv[0]);
	rec_fill(pu, W / 2, x0 / 2, y0 / 2, w / 2, h / 2, yuv[1]);
	rec_fill(pv, W / 2, x0 / 2, y0 / 2, w / 2, h / 2, yuv[2]);
}

static void rec_compose(uint64_t now)
{
	static const uint8_t col[][3] = {
		[REC_NONE]       = {100, 128, 128},
		[REC_OK]         = {150,  44,  21},
		[REC_WRONG]      = { 82,  90, 240},
		[REC_UNREADABLE] = {210,  16, 146},
		[REC_SELF]       = {235, 128, 128},
	};
	static const uint8_t black[3] = {16, 128, 128};
	uint32_t W = g_rec.n * g_rec.tw, H = g_rec.n * g_rec.th;
	uint8_t *py = g_rec.out;
	uint8_t *pu = py + (size_t)W * H;
	uint8_t *pv = pu + (size_t)W * H / 4;
	uint32_t r, c, y, b = REC_BORDER;

	for (r = 0; r < g_rec.n; r++) {
		for (c = 0; c < g_rec.n; c++) {
			size_t t = (size_t)r * g_rec.n + c;
			const uint8_t *tile = g_rec.tiles + t * REC_TILE_SZ;
			uint32_t x0 = c * g_rec.tw, y0 = r * g_rec.th;
			int st = g_rec.state[t];

			if (!g_rec.upd_ms[t]) {
				rec_rect(x0, y0, g_rec.tw, g_rec.th, black);
				st = REC_NONE;
			}
			else {
				for (y = 0; y < g_rec.th; y++)
					memcpy(py + (size_t)(y0 + y) * W + x0,
					       tile + y * g_rec.tw, g_rec.tw);
				for (y = 0; y < g_rec.th / 2; y++) {
					memcpy(pu + (size_t)(y0 / 2 + y) * W / 2
					       + x0 / 2,
					       tile + g_rec.tw * g_rec.th
					       + y * g_rec.tw / 2, g_rec.tw / 2);
					memcpy(pv + (size_t)(y0 / 2 + y) * W / 2
					       + x0 / 2,
					       tile + g_rec.tw * g_rec.th * 5 / 4
					       + y * g_rec.tw / 2, g_rec.tw / 2);
				}
				if (now - g_rec.upd_ms[t] > REC_STALE_MS)
					st = REC_NONE;
				if (g_rec.wrong_ms[t] &&
				    now - g_rec.wrong_ms[t] < REC_WRONG_HOLD_MS)
					st = REC_WRONG;
			}

			rec_rect(x0, y0, g_rec.tw, b, col[st]);
			rec_rect(x0, y0 + g_rec.th - b, g_rec.tw, b, col[st]);
			rec_rect(x0, y0, b, g_rec.th, col[st]);
			rec_rect(x0 + g_rec.tw - b, y0, b, g_rec.th, col[st]);
		}
	}
}

/* Main thread, REC_FPS times per second, wall clock paced */
static void rec_timeout(void *arg)
{
	size_t sz = (size_t)g_rec.n * g_rec.tw * g_rec.n * g_rec.th * 3 / 2;
	uint64_t now = tmr_jiffies(), next;

	(void)arg;

	pthread_mutex_lock(&g_rec.lock);
	rec_compose(now);
	pthread_mutex_unlock(&g_rec.lock);

	if (fputs("FRAME\n", g_rec.fp) < 0 ||
	    fwrite(g_rec.out, 1, sz, g_rec.fp) != sz) {
		re_fprintf(stderr, "sftloader: recording write failed\n");
		return;
	}
	g_rec.nframes++;

	next = g_rec.start_ms + (uint64_t)g_rec.nframes * 1000 / REC_FPS;
	tmr_start(&g_rec.tmr, next > now ? next - now : 0, rec_timeout, NULL);
}

static int rec_start(const char *path)
{
	uint32_t n = g_vid.n, i;
	FILE *fp;

	g_rec.tw = n <= 2 ? 640 : 320;
	g_rec.th = n <= 2 ? 480 : 240;

	g_rec.tiles = calloc((size_t)n * n, REC_TILE_SZ);
	g_rec.state = calloc((size_t)n * n, 1);
	g_rec.upd_ms = calloc((size_t)n * n, sizeof(*g_rec.upd_ms));
	g_rec.wrong_ms = calloc((size_t)n * n, sizeof(*g_rec.wrong_ms));
	g_rec.out = malloc((size_t)n * g_rec.tw * n * g_rec.th * 3 / 2);
	if (!g_rec.tiles || !g_rec.state || !g_rec.upd_ms || !g_rec.wrong_ms ||
	    !g_rec.out)
		return ENOMEM;

	fp = fopen(path, "wb");
	if (!fp)
		return errno;
	re_fprintf(fp, "YUV4MPEG2 W%u H%u F%u:1 Ip A1:1 C420jpeg\n",
		   n * g_rec.tw, n * g_rec.th, REC_FPS);

	re_printf("REC_LAYOUT file=%s n=%u tile=%ux%u fps=%u peers=",
		  path, n, g_rec.tw, g_rec.th, REC_FPS);
	for (i = 0; i < n; i++)
		re_printf("%s%s.%s", i ? "," : "",
			  g_vid.peers[i].userid, g_vid.peers[i].clientid);
	re_printf("\n");

	pthread_mutex_lock(&g_rec.lock);
	g_rec.n = n;
	g_rec.fp = fp;
	pthread_mutex_unlock(&g_rec.lock);

	tmr_init(&g_rec.tmr);
	g_rec.start_ms = tmr_jiffies();
	tmr_start(&g_rec.tmr, 0, rec_timeout, NULL);

	return 0;
}

static void rec_stop(void)
{
	FILE *fp;

	tmr_cancel(&g_rec.tmr);

	pthread_mutex_lock(&g_rec.lock);
	fp = g_rec.fp;
	g_rec.fp = NULL;
	pthread_mutex_unlock(&g_rec.lock);

	if (fp) {
		fclose(fp);
		re_printf("REC_DONE frames=%u\n", g_rec.nframes);
	}
}

/* Only call once the media threads are gone (after wcall_close) */
static void rec_free(void)
{
	free(g_rec.tiles);
	free(g_rec.state);
	free(g_rec.upd_ms);
	free(g_rec.wrong_ms);
	free(g_rec.out);
	g_rec.tiles = g_rec.state = g_rec.out = NULL;
	g_rec.upd_ms = g_rec.wrong_ms = NULL;
	g_rec.n = 0;
}

/*
 * Sender side badge for recordings: a big coloured letter (A, B, ...)
 * per user in the bottom right corner, encoded and forwarded with the
 * video, so a frame shown under the wrong user is visible to a person.
 */
#define REC_BADGE_SCALE 10
#define REC_BADGE_PAD   10

static void rec_badge(struct avs_vidframe *f, int idx)
{
	static const uint8_t glyph[][7] = {
		{0x0e, 0x11, 0x11, 0x1f, 0x11, 0x11, 0x11}, /* A */
		{0x1e, 0x11, 0x11, 0x1e, 0x11, 0x11, 0x1e}, /* B */
		{0x0e, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0e}, /* C */
		{0x1c, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1c}, /* D */
		{0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x1f}, /* E */
		{0x1f, 0x10, 0x10, 0x1e, 0x10, 0x10, 0x10}, /* F */
	};
	static const uint8_t col[][3] = {
		{ 82,  90, 240}, /* red */
		{ 41, 240, 110}, /* blue */
		{145,  54,  34}, /* green */
		{152,  50, 188}, /* orange */
		{ 84, 186, 175}, /* purple */
		{170, 166,  16}, /* cyan */
	};
	int ng = (int)(sizeof(glyph) / sizeof(glyph[0]));
	int bw = 5 * REC_BADGE_SCALE + 2 * REC_BADGE_PAD;
	int bh = 7 * REC_BADGE_SCALE + 2 * REC_BADGE_PAD;
	int x0 = f->w - bw - 16, y0 = f->h - bh - 16;
	int x, y;

	if (idx < 0 || idx >= ng || f->type != AVS_VIDFRAME_I420 ||
	    x0 < 0 || y0 < 0)
		return;
	x0 &= ~1;
	y0 &= ~1;

	for (y = 0; y < bh; y++) {
		uint8_t *py = f->y + (size_t)(y0 + y) * f->ys + x0;
		int gy = (y - REC_BADGE_PAD) / REC_BADGE_SCALE;

		for (x = 0; x < bw; x++) {
			int gx = (x - REC_BADGE_PAD) / REC_BADGE_SCALE;
			bool on = x >= REC_BADGE_PAD && y >= REC_BADGE_PAD &&
				gx < 5 && gy < 7 &&
				(glyph[idx][gy] & (0x10 >> gx));

			py[x] = on ? 235 : col[idx][0];
		}
	}
	for (y = 0; y < bh / 2; y++) {
		uint8_t *pu = f->u + (size_t)(y0 / 2 + y) * f->us + x0 / 2;
		uint8_t *pv = f->v + (size_t)(y0 / 2 + y) * f->vs + x0 / 2;
		int gy = (2 * y - REC_BADGE_PAD) / REC_BADGE_SCALE;

		for (x = 0; x < bw / 2; x++) {
			int gx = (2 * x - REC_BADGE_PAD) / REC_BADGE_SCALE;
			bool on = 2 * x >= REC_BADGE_PAD &&
				2 * y >= REC_BADGE_PAD && gx < 5 && gy < 7 &&
				(glyph[idx][gy] & (0x10 >> gx));

			pu[x] = on ? 128 : col[idx][1];
			pv[x] = on ? 128 : col[idx][2];
		}
	}
}

/* Called from the capture thread, once per sending user */
static void vid_stamp_handler(struct avs_vidframe *frame,
			      const char *userid_self,
			      const char *clientid_self,
			      void *arg)
{
	int idx = vid_peer_index(userid_self, clientid_self);

	(void)arg;

	if (idx >= 0) {
		test_capturer_stamp_id(frame, (uint16_t)(idx + 1));
		if (sftloader->rec_file)
			rec_badge(frame, idx);
		rec_put(idx, idx, frame, REC_SELF);
	}
}

/* Called from the render thread for every decoded frame */
static void vid_render_tap(const struct avs_vidframe *frame,
			   const char *userid_self,
			   const char *clientid_self,
			   const char *userid_remote,
			   const char *clientid_remote,
			   void *arg)
{
	int ridx = vid_peer_index(userid_self, clientid_self);
	int sidx = vid_peer_index(userid_remote, clientid_remote);
	int32_t id;
	struct vid_rx *rx;

	(void)arg;

	if (ridx < 0)
		return;

	id = test_capturer_read_id(frame);
	rec_put(ridx, sidx, frame, id == sidx + 1 ? REC_OK
				  : id > 0 ? REC_WRONG : REC_UNREADABLE);

	pthread_mutex_lock(&g_vid.lock);
	if (sidx < 0) {
		g_vid.unknown[ridx]++;
	}
	else {
		rx = &g_vid.rx[ridx * g_vid.n + sidx];
		rx->frames++;
		if (id == sidx + 1) {
			uint64_t now = tmr_jiffies();

			rx->ok++;
			if (rx->last_ms && now - rx->last_ms > VID_GAP_MS) {
				re_printf("VIDEO_GAP t=%llu recv=%s.%s "
					  "from=%s.%s gap_ms=%llu\n",
					  (unsigned long long)t_rel(now),
					  g_vid.peers[ridx].userid,
					  g_vid.peers[ridx].clientid,
					  g_vid.peers[sidx].userid,
					  g_vid.peers[sidx].clientid,
					  (unsigned long long)
					  (now - rx->last_ms));
			}
			if (!rx->first_ms) {
				rx->first_ms = now;
			}
			else if (now >= rx->first_ms + VID_WARMUP_MS) {
				if (rx->meas_frames) {
					uint64_t gap = now - rx->last_ms;

					if (gap > rx->max_gap_ms)
						rx->max_gap_ms = (uint32_t)gap;
				}
				else {
					rx->meas_ms = now;
				}
				rx->meas_frames++;
			}
			rx->last_ms = now;
		}
		else if (id > 0) {
			rx->wrong++;
			rx->wrong_id = id;
		}
		else {
			rx->unreadable++;
		}
	}
	pthread_mutex_unlock(&g_vid.lock);
}

/* Frames per second of a pair after the warm-up, 0 if not enough frames */
static double vid_rx_fps(const struct vid_rx *rx)
{
	uint64_t span;

	if (rx->meas_frames < 2)
		return 0.0;

	span = rx->last_ms - rx->meas_ms;
	if (!span)
		return 0.0;

	return (double)(rx->meas_frames - 1) * 1000.0 / (double)span;
}

/* Prints per-pair results, returns the number of failed pairs.
 * A pair fails if no correctly stamped frame was received,
 * if any frame carried another sender's stamp,
 * or (with -F) if its frame rate is below the minimum.
 */
static uint32_t vid_report(const char *tag)
{
	uint32_t r, s;
	uint32_t nfailed = 0;
	uint32_t nslow = 0;
	double worst_fps = -1.0;

	if (!g_vid.n)
		return 0;

	pthread_mutex_lock(&g_vid.lock);
	for (r = 0; r < g_vid.n; ++r) {
		for (s = 0; s < g_vid.n; ++s) {
			struct vid_rx *rx = &g_vid.rx[r * g_vid.n + s];
			const char *wrong_from = "-";
			double fps;
			bool slow;

			if (r == s)
				continue;

			if (rx->wrong_id > 0 &&
			    (uint32_t)rx->wrong_id <= g_vid.n)
				wrong_from = g_vid.peers[rx->wrong_id - 1].userid;

			fps = vid_rx_fps(rx);
			slow = sftloader->min_fps > 0
				&& fps < sftloader->min_fps;
			if (worst_fps < 0 || fps < worst_fps)
				worst_fps = fps;
			if (slow)
				++nslow;

			if (rx->ok == 0 || rx->wrong > 0 || slow)
				++nfailed;

			re_printf("VIDEO_RX[%s] recv=%s.%s from=%s.%s "
				  "frames=%u ok=%u wrong=%u unreadable=%u "
				  "wrong_from=%s fps=%.1f max_gap_ms=%u%s\n",
				  tag,
				  g_vid.peers[r].userid, g_vid.peers[r].clientid,
				  g_vid.peers[s].userid, g_vid.peers[s].clientid,
				  rx->frames, rx->ok, rx->wrong,
				  rx->unreadable, wrong_from,
				  fps, rx->max_gap_ms,
				  slow ? " LOW_FPS" : "");
		}
		if (g_vid.unknown[r]) {
			re_printf("VIDEO_RX[%s] recv=%s.%s from=unknown "
				  "frames=%u\n",
				  tag,
				  g_vid.peers[r].userid, g_vid.peers[r].clientid,
				  g_vid.unknown[r]);
		}
	}
	pthread_mutex_unlock(&g_vid.lock);

	if (sftloader->min_fps > 0) {
		re_printf("VIDEO_FPS[%s]: %s min_fps=%.1f worst_fps=%.1f "
			  "slow_pairs=%u\n",
			  tag, nslow ? "FAIL" : "PASS",
			  sftloader->min_fps, worst_fps < 0 ? 0.0 : worst_fps,
			  nslow);
	}

	return nfailed;
}

static void vid_report_timeout(void *arg)
{
	(void)arg;

	vid_report("progress");
	tmr_start(&sftloader->tmr_vreport, VID_REPORT_MS,
		  vid_report_timeout, NULL);
}

static int vid_verify_init(void)
{
	struct le *le;
	uint32_t i = 0;

	g_vid.n = list_count(&sftloader->userl);
	if (g_vid.n == 0 || g_vid.n > 0xFFFE)
		return EINVAL;

	g_vid.peers = calloc(g_vid.n, sizeof(*g_vid.peers));
	g_vid.rx = calloc((size_t)g_vid.n * g_vid.n, sizeof(*g_vid.rx));
	g_vid.unknown = calloc(g_vid.n, sizeof(*g_vid.unknown));
	if (!g_vid.peers || !g_vid.rx || !g_vid.unknown)
		return ENOMEM;

	LIST_FOREACH(&sftloader->userl, le) {
		struct sft_user *su = le->data;

		str_ncpy(g_vid.peers[i].userid, su->userid, VID_ID_LEN);
		str_ncpy(g_vid.peers[i].clientid, su->clientid, VID_ID_LEN);
		re_printf("vid_verify: user %s.%s stamps id %u\n",
			  su->userid, su->clientid, i + 1);
		++i;
	}

	capture_source_set_stamp_handler(vid_stamp_handler, NULL);
	peerflow_set_render_tap(vid_render_tap, NULL);

	tmr_start(&sftloader->tmr_vreport, VID_REPORT_MS,
		  vid_report_timeout, NULL);

	return 0;
}

/* Returns true if every pair received correctly stamped video */
static bool vid_verify_stop(void)
{
	uint32_t npairs = g_vid.n ? g_vid.n * (g_vid.n - 1) : 0;
	uint32_t nfailed;

	capture_source_set_stamp_handler(NULL, NULL);
	peerflow_set_render_tap(NULL, NULL);

	nfailed = vid_report("final");

	re_printf("VIDEO_VERIFY: %s pairs=%u failed=%u\n",
		  nfailed ? "FAIL" : "PASS", npairs, nfailed);

	return nfailed == 0;
}

/* Only call once the media threads are gone (after wcall_close) */
static void vid_verify_free(void)
{
	g_vid.n = 0;
	free(g_vid.peers);
	free(g_vid.rx);
	free(g_vid.unknown);
	g_vid.peers = NULL;
	g_vid.rx = NULL;
	g_vid.unknown = NULL;
}

static int create_user(struct sft_user **sup,
		       const char *userid, const char *clientid)
{
	struct sft_user *su;
	
	su = mem_zalloc(sizeof(*su), su_destructor);
	if (!su)
		return ENOMEM;

	str_dup(&su->userid, userid);
	str_dup(&su->clientid, clientid);
	str_dup(&su->convid, sftloader->convid);
	if (sftloader->sft_url)
		str_dup(&su->sft_url, sftloader->sft_url);
	if (sftloader->sfts_all)
		str_dup(&su->sfts_all, sftloader->sfts_all);
	su->is_federating = sftloader->is_federating;
	su->answer_ms = sftloader->p2p ? 500 : -1;
	su->ncalls = sftloader->ncalls;
	su->duration = sftloader->duration;
	su->video_state = WCALL_VIDEO_STATE_STOPPED;

	tmr_init(&su->tmr.t);
	tmr_init(&su->tmr.duration);
	tmr_init(&su->tmr.video);
	tmr_init(&su->tmr.rotate);
	/* Start every receiver at a different tile */
	su->vpeers.rot = sftloader->nusers_created++;

	su->wuser = wcall_create(su->userid,
				 su->clientid,
				 ready_handler,
				 send_handler,
				 sft_handler,
				 incoming_handler,
				 NULL,
				 NULL,
				 estab_handler,
				 close_handler,
				 NULL,
				 cfg_handler,
				 NULL,
				 NULL,
				 su);

	list_append(&sftloader->userl, &su->le, su);

	if (sftloader->audio_play || sftloader->audio_rec)
		wcall_set_audio_files(su->wuser, sftloader->audio_play,
				      sftloader->audio_rec);

	/* Relay-only ICE (privacy mode), so all media and the DTLS
	 * handshake go through the -T TURN server.
	 */
	if (sftloader->turn)
		wcall_enable_privacy(su->wuser, 1);

	wcall_set_req_clients_handler(su->wuser, req_clients_handler);
	wcall_set_req_new_epoch_handler(su->wuser, req_new_epoch_handler);
	wcall_set_participant_changed_handler(su->wuser, participant_changed_handler, su);
	wcall_set_network_quality_handler(su->wuser, quality_handler, 10, su);

	re_printf("create_user: su: %p wuser=0x%08x %s.%s\n",
		  su, su->wuser, su->userid, su->clientid);

	if (sup)
		*sup = su;

	return 0;
}

static int create_numbered_user(uint32_t uidno, uint32_t cidno)
{
	char userid[ECONN_ID_LEN];
	char clientid[ECONN_ID_LEN];

	snprintf(userid, sizeof(userid), "usr%05u", uidno);
	snprintf(clientid, sizeof(clientid), "%04u", cidno);

	return create_user(NULL, userid, clientid);
}

/* Join an optional "sfts_all" value (array of strings, or a comma
 * separated string) into a comma separated string.
 */
static int sfts_all_from_json(char **dstp, struct json_object *jusr)
{
	struct json_object *jall;
	struct mbuf *mb = NULL;
	int i, n;
	int err = 0;

	if (!json_object_object_get_ex(jusr, "sfts_all", &jall) || !jall)
		return 0;

	if (!jzon_is_array(jall))
		return str_dup(dstp, json_object_get_string(jall));

	n = json_object_array_length(jall);
	if (n == 0)
		return 0;

	mb = mbuf_alloc(256);
	if (!mb)
		return ENOMEM;

	for (i = 0; i < n; ++i) {
		struct json_object *jurl = json_object_array_get_idx(jall, i);
		const char *url = jurl ? json_object_get_string(jurl) : NULL;

		if (!url)
			continue;
		err = mbuf_printf(mb, "%s%s", mb->end ? "," : "", url);
		if (err)
			goto out;
	}

	mb->pos = 0;
	err = mbuf_strdup(mb, dstp, mb->end);

 out:
	mem_deref(mb);
	return err;
}

/* Load per-user config from a JSON file:
 * [
 *   {"userid": "usrA", "clientid": "0000",
 *    "sft_url": "https://sft1[|user|cred]",
 *    "sfts_all": ["https://sft1", ...] | "https://sft1,https://sft2",
 *    "is_federating": true,
 *    "answer_ms": 1000,
 *    "audio_play": "a.pcm", "audio_rec": "b.pcm"},
 *   ...
 * ]
 * Only "userid" is mandatory, other fields default to the global
 * -c/-s/-S/-f values. The first entry starts the call.
 */
static int load_users_cfg(const char *path)
{
	struct json_object *jarr = NULL;
	struct mbuf *mb = NULL;
	FILE *fp;
	char buf[4096];
	size_t n;
	int i, nusers;
	int err = 0;

	fp = fopen(path, "r");
	if (!fp) {
		err = errno;
		re_fprintf(stderr, "sftloader: cannot open %s: %m\n",
			   path, err);
		return err;
	}

	mb = mbuf_alloc(sizeof(buf));
	if (!mb) {
		err = ENOMEM;
		goto out;
	}
	while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
		err = mbuf_write_mem(mb, (uint8_t *)buf, n);
		if (err)
			goto out;
	}

	err = jzon_decode(&jarr, (char *)mb->buf, mb->end);
	if (err || !jzon_is_array(jarr)) {
		re_fprintf(stderr, "sftloader: %s: expected a JSON array\n",
			   path);
		err = err ? err : EINVAL;
		goto out;
	}

	nusers = json_object_array_length(jarr);
	for (i = 0; i < nusers; ++i) {
		struct json_object *jusr = json_object_array_get_idx(jarr, i);
		struct sft_user *su = NULL;
		const char *userid;
		char clientid[ECONN_ID_LEN];
		char *str = NULL;
		int answer_ms;
		int val;

		userid = jusr ? jzon_str(jusr, "userid") : NULL;
		if (!userid) {
			re_fprintf(stderr, "sftloader: %s: entry %d has "
				   "no userid\n", path, i);
			err = EINVAL;
			goto out;
		}
		if (jzon_str(jusr, "clientid"))
			str_ncpy(clientid, jzon_str(jusr, "clientid"),
				 sizeof(clientid));
		else
			snprintf(clientid, sizeof(clientid), "%04u",
				 sftloader->clientno);

		err = create_user(&su, userid, clientid);
		if (err)
			goto out;

		if (0 == jzon_strdup(&str, jusr, "sft_url")) {
			mem_deref(su->sft_url);
			su->sft_url = str;
			str = NULL;
		}

		err = sfts_all_from_json(&str, jusr);
		if (err)
			goto out;
		if (str) {
			mem_deref(su->sfts_all);
			su->sfts_all = str;
		}

		su->is_federating = jzon_bool_opt(jusr, "is_federating",
						  su->is_federating);
		if (0 == jzon_int(&answer_ms, jusr, "answer_ms"))
			su->answer_ms = answer_ms;
		if (0 == jzon_int(&val, jusr, "duration_ms") && val >= 0)
			su->duration = (uint32_t)val;
		if (0 == jzon_int(&val, jusr, "calls") && val > 0)
			su->ncalls = val;
		if (jzon_str(jusr, "audio_play") || jzon_str(jusr, "audio_rec")) {
			wcall_set_audio_files(su->wuser,
					      jzon_str(jusr, "audio_play"),
					      jzon_str(jusr, "audio_rec"));
		}

		re_printf("user[%d]: %s.%s sft=%s all=%s fed=%d answer=%d "
			  "duration=%u calls=%d\n",
			  i, su->userid, su->clientid,
			  su->sft_url, su->sfts_all,
			  su->is_federating, su->answer_ms,
			  su->duration, su->ncalls);
	}
	sftloader->nusers = nusers;

 out:
	fclose(fp);
	mem_deref(mb);
	mem_deref(jarr);

	return err;
}

//static void call_timeout(void *arg);


static void end_timeout(void *arg)
{
	struct sft_user *su = arg;

	re_printf("end_timeout(%p): wuser=%08x\n", su, su->wuser);
	user_event(su, "leave");
	
	wcall_end(su->wuser, su->convid);
}


#if 0
static void call_timeout(void *arg)
{
	char cs_buf[2048];
	size_t cs_len = sizeof(cs_buf);
	struct le *le = NULL;

	uint32_t rmo;

	rmo = rand_u32() % 120000;
	if (rmo < 30000)
		rmo += 30000;

	create_confstart(cs_buf, &cs_len);

	LIST_FOREACH(&sftloader->userl, le) {
		struct sft_user *uu = le->data;

		wcall_recv_msg(uu->wuser,
			       (uint8_t*)cs_buf, cs_len,
			       0, 0,
			       sftloader->convid,
			       fake_userid, fake_clientid,
			       WCALL_CONV_TYPE_CONFERENCE_MLS);
	}

	//tmr_start(&su->tmr_duration, sftloader->duration, end_timeout, su);
}
#endif

static void start_call(struct sft_user *su)
{
	int call_type = sftloader->use_video ? WCALL_CALL_TYPE_VIDEO
	                                     : WCALL_CALL_TYPE_NORMAL;

        wcall_start(su->wuser, sftloader->convid, call_type,
		    sftloader->p2p ? WCALL_CONV_TYPE_ONEONONE
				   : WCALL_CONV_TYPE_CONFERENCE_MLS, 1, 0);

	user_event(su, "join");

	/* The caller must leave too, or the process never ends */
	if (su->duration)
		tmr_start(&su->tmr.duration, su->duration,
			  end_timeout, su);
}

static void start_timeout(void *arg)
{
	struct le *le = sftloader->userl.head;
	struct sft_user *su = le ? le->data : NULL;


	/* -2 answer: wait for the peer's call */
	if (su && sftloader->p2p != P2P_ANSWER)
	  start_call(su);
#if 0
	if (su) {
	    tmr_start(&su->tmr.t, 500, call_timeout, su);
	}
#endif
}

static const char *level_prefix(enum log_level level)
{
	switch (level) {

	case LOG_LEVEL_DEBUG: return "DEBUG  : ";
	case LOG_LEVEL_INFO:  return "INFO   : ";
	case LOG_LEVEL_WARN:  return "WARNING: ";
	case LOG_LEVEL_ERROR: return "ERROR  : ";
	default:              return "       : ";
	}
}


static void log_handler(int level,
			const char *msg,
			void *arg /*any*/)
{
	static struct lock *log_lock = NULL;
	struct timeval tv;
	const pthread_t tid = pthread_self();

	if (!log_lock) {
		lock_alloc(&log_lock);
	}

	lock_write_get(log_lock);

	if (gettimeofday(&tv, NULL) != 0) {
		re_fprintf(sftloader->logfp, "T(0x%08x) %s",
			   (void *)tid,
			   level_prefix(level), msg);
	}
	else {
		struct tm  tstruct;
		uint32_t tms;
		char timebuf[64];

		memset(timebuf, 0, 64);
		tstruct = *localtime(&tv.tv_sec);
		tms = tv.tv_usec / 1000;
		strftime(timebuf, sizeof(timebuf), "%m-%d %X", &tstruct);
		re_fprintf(sftloader->logfp, "%s.%03u T(0x%08x) %s%s",
			   timebuf, tms,
			   (void *)tid,
			   level_prefix(level), msg);
	}

	lock_rel(log_lock);
}

static void shutdown_timeout(void *arg)
{
	struct le *le = NULL;

	LIST_FOREACH(&sftloader->userl, le) {
		struct sft_user *su = le ? le->data : NULL;
		if (su) {
			wcall_end(su->wuser, su->convid);
		}
	}

	list_flush(&sftloader->userl);
	re_cancel();
}

static void signal_handler(int sig)
{
	re_printf("sftloader: signal: %d received\n", sig);

	if (!sftloader->running) {
		re_cancel();
	}
	
	sftloader->running = false;

	tmr_start(&sftloader->tmr, 1, shutdown_timeout, NULL);
}


static void sl_destructor(void *arg)
{
	struct sftloader *sl = arg;

	mem_deref(sl->convid);
	mem_deref(sl->sft_url);
	mem_deref(sl->sfts_all);
	mem_deref(sl->users_cfg);
	mem_deref(sl->rec_file);
	mem_deref(sl->audio_play);
	mem_deref(sl->audio_rec);
	mem_deref(sl->ext_peers);
	mem_deref(sl->dnsc);
	
}

/* -2/-X: one incoming message per line,
 * userid TAB clientid TAB message
 */
static void p2p_recv_line(char *line)
{
	struct le *le;
	char *userid = line;
	char *clientid;
	char *msg;
	uint32_t now = (uint32_t)time(NULL);

	clientid = strchr(userid, '\t');
	if (!clientid)
		goto bad;
	*clientid++ = '\0';
	msg = strchr(clientid, '\t');
	if (!msg)
		goto bad;
	*msg++ = '\0';

	re_printf("p2p_recv: from %s.%s JSON=%s\n", userid, clientid, msg);

	/* -2: the one user; -X: every user in this process */
	LIST_FOREACH(&sftloader->userl, le) {
		struct sft_user *su = le->data;

		wcall_recv_msg(su->wuser, (uint8_t *)msg, strlen(msg),
			       now, now, sftloader->convid, userid, clientid,
			       sftloader->p2p ? WCALL_CONV_TYPE_ONEONONE
					      : WCALL_CONV_TYPE_CONFERENCE_MLS,
			       0);
	}
	return;

 bad:
	warning("p2p_recv: bad line: %s\n", line);
}

static void p2p_stdin_handler(int flags, void *arg)
{
	struct mbuf *mb = sftloader->p2p_in;
	uint8_t buf[4096];
	ssize_t n;
	size_t start = 0;
	size_t i;

	(void)flags;
	(void)arg;

	n = read(STDIN_FILENO, buf, sizeof(buf));
	if (n <= 0) {
		struct le *le;

		/* Harness went away: end the calls */
		re_printf("p2p: stdin closed\n");
		fd_close(STDIN_FILENO);
		LIST_FOREACH(&sftloader->userl, le) {
			struct sft_user *su = le->data;

			wcall_end(su->wuser, sftloader->convid);
		}
		return;
	}

	mbuf_set_pos(mb, mb->end);
	mbuf_write_mem(mb, buf, (size_t)n);

	for (i = 0; i < mb->end; ++i) {
		if (mb->buf[i] != '\n')
			continue;
		mb->buf[i] = '\0';
		if (i > start)
			p2p_recv_line((char *)mb->buf + start);
		start = i + 1;
	}

	/* Keep the partial line */
	if (start) {
		memmove(mb->buf, mb->buf + start, mb->end - start);
		mb->end -= start;
	}
}

static int p2p_init(void)
{
	sftloader->p2p_out = fdopen(3, "w");
	if (!sftloader->p2p_out) {
		re_fprintf(stderr, "sftloader: -2/-X need fd 3 open for "
			   "outgoing messages\n");
		return EBADF;
	}

	sftloader->p2p_in = mbuf_alloc(8192);
	if (!sftloader->p2p_in)
		return ENOMEM;

	return fd_listen(STDIN_FILENO, FD_READ, p2p_stdin_handler, NULL);
}

static void usage(void)
{
	re_fprintf(stderr,
		   "usage: sftloader [options]\n"
		   "(see tools/sftloader/README.md for examples)\n"
		   "\t-h            show this help\n"
		   "\t-u <n>        number of users (usr00000, usr00001, ...)\n"
		   "\t-c <n>        clientid number (default 0 -> \"0000\")\n"
		   "\t-s <url>      SFT url (url[|user|cred])\n"
		   "\t-S <urls>     comma separated list of all SFTs\n"
		   "\t-f            federating\n"
		   "\t-C <file>     per-user config JSON, overrides -u\n"
		   "\t-i <convid>   conversation id (default: random uuid)\n"
		   "\t-n <n>        number of calls per user (default: endless)\n"
		   "\t-d <sec>      call duration (default: until killed)\n"
		   "\t-t <ms>       timeout (currently unused)\n"
		   "\t-v            send video\n"
		   "\t-V            stamp and verify received video (implies -v),\n"
		   "\t              exit 1 if any pair got no or wrong video\n"
		   "\t-P <pattern>  video pattern: head (default) or octo\n"
		   "\t-W <n>        request at most n video streams (default 9)\n"
		   "\t-R <ms>       tile switching: rotate the requested video\n"
		   "\t              streams every ms (use with -W < senders)\n"
		   "\t-F <fps>      fail pairs that receive fewer than fps frames\n"
		   "\t              per second, measured 3 s after their first\n"
		   "\t              frame (implies -V, not with -R)\n"
		   "\t-Y <ms>       start every user's video at the same time,\n"
		   "\t              ms after start (instead of random 2-7s\n"
		   "\t              after joining)\n"
		   "\t-D <file>     record a mosaic Y4M of all decoded video\n"
		   "\t              (rows: receivers, columns: senders; implies -V)\n"
		   "\t-Q            offer post-quantum DTLS key exchange\n"
		   "\t              (X25519MLKEM768, needs DTLS 1.3)\n"
		   "\t-T <url>      relay all media via this TURN server\n"
		   "\t              (url|username|credential, e.g.\n"
		   "\t              turn:host:3478?transport=tcp|u|p)\n"
		   "\t-2 <role>     1:1 peer-to-peer call (no SFT) with one\n"
		   "\t              user and a peer outside this process:\n"
		   "\t              role call or answer. Messages to the peer\n"
		   "\t              go to fd 3, messages from it come on\n"
		   "\t              stdin, one per line:\n"
		   "\t              userid TAB clientid TAB message\n"
		   "\t              (needs -i; set the user id with -C)\n"
		   "\t-X <peers>    conference members outside this process:\n"
		   "\t              userid:clientid,... Messages go out\n"
		   "\t              and come in as with -2 (needs -i)\n"
		   "\t-a <file>     send this audio instead of the test tone:\n"
		   "\t              raw 16-bit mono PCM, 16 kHz, looped\n"
		   "\t-A <file>     write received audio to file (same format)\n"
		   "\t              (-a/-A: one user only; with -A and no -a\n"
		   "\t              silence is sent)\n"
		   "\t-l <file>     log file\n");
}

int main(int argc, char **argv)
{
	uint32_t i;
	int ret = 0;

	sftloader = mem_zalloc(sizeof(*sftloader), sl_destructor);
	
	sftloader->ncalls = INFINITE;
	sftloader->clientno = 0;
	sftloader->logfp = stdout;
	sftloader->max_vstreams = 9;

	for (;;) {
		const int c = getopt(argc, argv, "2:A:a:C:c:D:d:F:fhi:l:n:P:QR:s:S:t:T:u:vVW:X:Y:");

		if (c < 0)
			break;

		switch (c) {
		case '2':
			if (streq(optarg, "call")) {
				sftloader->p2p = P2P_CALL;
			}
			else if (streq(optarg, "answer")) {
				sftloader->p2p = P2P_ANSWER;
			}
			else {
				re_fprintf(stderr, "sftloader: -2 must be "
					   "call or answer\n");
				return 2;
			}
			break;

		case 'X':
			str_dup(&sftloader->ext_peers, optarg);
			break;

		case 'a':
			str_dup(&sftloader->audio_play, optarg);
			break;

		case 'A':
			str_dup(&sftloader->audio_rec, optarg);
			break;

		case 'C':
			str_dup(&sftloader->users_cfg, optarg);
			break;

		case 'h':
			usage();
			return 0;

		case 'c':
			sftloader->clientno = atoi(optarg);
			break;

		case 'd':
			sftloader->duration = atoi(optarg) * 1000;
			break;

		case 'f':
			sftloader->is_federating = true;
			break;

		case 'i':
			str_dup(&sftloader->convid, optarg);
			break;

		case 'l':
			sftloader->logfp = fopen(optarg, "w");
			break;

		case 'n':
			sftloader->ncalls = atoi(optarg);
			break;

		case 'P':
			if (streq(optarg, "octo")) {
				sftloader->video_octo = true;
			}
			else if (streq(optarg, "head")) {
				sftloader->video_octo = false;
			}
			else {
				re_fprintf(stderr, "sftloader: unknown video "
					   "pattern: %s\n", optarg);
				usage();
				return 2;
			}
			break;

		case 'Y':
			sftloader->video_sync_ms = atoi(optarg);
			break;

		case 'F':
			sftloader->min_fps = atof(optarg);
			if (sftloader->min_fps <= 0) {
				re_fprintf(stderr, "sftloader: -F must be "
					   "> 0\n");
				return 2;
			}
			sftloader->use_video = true;
			sftloader->verify_video = true;
			break;

		case 'R':
			sftloader->rotate_ms = atoi(optarg);
			break;

		case 'W':
			sftloader->max_vstreams = atoi(optarg);
			if (sftloader->max_vstreams < 1) {
				re_fprintf(stderr, "sftloader: -W must be "
					   ">= 1\n");
				return 2;
			}
			break;

		case 's':
			str_dup(&sftloader->sft_url, optarg);
			break;

		case 'T':
			str_dup(&sftloader->turn, optarg);
			break;

		case 'S':
		        str_dup(&sftloader->sfts_all, optarg);
			break;

		case 't':
			sftloader->tmo = atoi(optarg);
			break;

		case 'u':
			sftloader->nusers = atoi(optarg);
			break;

		case 'v':
			sftloader->use_video = true;
			break;

		case 'D':
			str_dup(&sftloader->rec_file, optarg);
			sftloader->use_video = true;
			sftloader->verify_video = true;
			break;

		case 'V':
			sftloader->use_video = true;
			sftloader->verify_video = true;
			break;

		case 'Q':
			sftloader->dtls_pqc = true;
			break;

		default:
			break;
		}
	}

	if (sftloader->p2p) {
		if (sftloader->nusers > 1 || !sftloader->convid) {
			re_fprintf(stderr, "sftloader: -2 needs -i <convid> "
				   "and one user (-u 1, or -C with one)\n");
			return 2;
		}
		sftloader->nusers = 1;
		/* One call, then exit */
		if (sftloader->ncalls == (uint32_t)INFINITE)
			sftloader->ncalls = 1;
	}

	if (sftloader->ext_peers &&
	    (sftloader->p2p || !sftloader->convid)) {
		re_fprintf(stderr, "sftloader: -X needs -i <convid> "
			   "and can't be used with -2\n");
		return 2;
	}

	if (sftloader->min_fps > 0 && sftloader->rotate_ms) {
		/* With rotation a pair only gets video part of the time */
		re_fprintf(stderr, "sftloader: -F can't be used with -R\n");
		return 2;
	}

	sftloader->running = true;
	wcall_set_log_handler(log_handler, NULL);
	fd_setsize(0);	
	fd_setsize(1048576);	
	wcall_init(0);
	wcall_set_mode(WCALL_MODE_DIRECT);
	wcall_set_dtls_pqc(sftloader->dtls_pqc);
	wcall_setup_ex(AVS_FLAG_AUDIO_TEST);
	sl_dns_init(&sftloader->dnsc);
	if (!sftloader->convid)
		uuid_v4(&sftloader->convid);

	if (sftloader->use_video) {
		test_capturer_init();
		if (sftloader->video_octo)
			test_capturer_start_dynamic(640,480,15);
		else
			test_capturer_start_head(640,480,15);
	}
	if (sftloader->users_cfg) {
		if (load_users_cfg(sftloader->users_cfg)) {
			list_flush(&sftloader->userl);
			ret = 2;
			goto out;
		}
	}
	else {
		for (i = 0; i < sftloader->nusers; ++i) {
			create_numbered_user(i, sftloader->clientno);
		}
	}
	tmr_init(&sftloader->tmr);
	tmr_init(&sftloader->tmr_vreport);
	if (sftloader->verify_video) {
		if (vid_verify_init()) {
			re_fprintf(stderr, "sftloader: video verify init "
				   "failed\n");
			list_flush(&sftloader->userl);
			ret = 2;
			goto out;
		}
	}
	if (sftloader->rec_file) {
		int err = rec_start(sftloader->rec_file);

		if (err) {
			re_fprintf(stderr, "sftloader: recording to %s "
				   "failed: %m\n", sftloader->rec_file, err);
			list_flush(&sftloader->userl);
			ret = 2;
			goto out;
		}
	}
	if ((sftloader->audio_play || sftloader->audio_rec) &&
	    list_count(&sftloader->userl) != 1) {
		/* All users would write the same file */
		re_fprintf(stderr, "sftloader: -a/-A need exactly one user\n");
		list_flush(&sftloader->userl);
		ret = 2;
		goto out;
	}
	if (sftloader->p2p && list_count(&sftloader->userl) != 1) {
		re_fprintf(stderr, "sftloader: -2 needs exactly one user\n");
		list_flush(&sftloader->userl);
		ret = 2;
		goto out;
	}
	if ((sftloader->p2p || sftloader->ext_peers) && p2p_init()) {
		list_flush(&sftloader->userl);
		ret = 2;
		goto out;
	}
	sftloader->t0 = tmr_jiffies();
	tmr_start(&sftloader->tmr, 500, start_timeout, NULL);
	
	re_main(signal_handler);

 out:
	tmr_cancel(&sftloader->tmr);
	tmr_cancel(&sftloader->tmr_vreport);
	rec_stop();

	if (sftloader->use_video) {
		test_capturer_stop();
	}

	if (sftloader->verify_video) {
		/* Keep an earlier setup error (2) if there was one */
		if (!vid_verify_stop() && ret == 0)
			ret = 1;
	}
	
	wcall_close();

	vid_verify_free();
	rec_free();

	/* Same for the -2 relay: send_handler() writes to p2p_out */
	if (sftloader->p2p_out) {
		fclose(sftloader->p2p_out);
		sftloader->p2p_out = NULL;
	}
	sftloader->p2p_in = mem_deref(sftloader->p2p_in);

	/* Only now: the AVS threads log to it until wcall_close() */
	if (sftloader->logfp != stdout) {
		fclose(sftloader->logfp);
		sftloader->logfp = stdout;
	}

	mem_deref(sftloader);
	
	
	//tmr_debug();
	//mem_debug();
	
	return ret;
}
