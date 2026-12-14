/*
* Wire
* Copyright (C) 2026 Wire Swiss GmbH
*
* This program is free software: you can redistribute it and/or modify
* it under the terms of the GNU General Public License as published by
* the Free Software Foundation, either version 3 of the License, or
* (at your option) any later version.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty of
* MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program. If not, see <http://www.gnu.org/licenses/>.
*/

/*
 * Reproduces the crash sftloader hits when a call ends while a stats
 * request is in flight:
 *
 *   thread "webrtc":  RTCStatsCollector::DeliverReport
 *                     -> scoped_refptr<RTCStatsCollectorCallback> on the
 *                        freed wire::NetStatsCallback
 *   other thread:     peerflow_close -> pf_destructor
 *                     (delete pf->netStatsCb, then pf->peerConn = NULL)
 *
 * sftloader runs wcall in WCALL_MODE_DIRECT with a mediamgr, so its
 * incoming handler used to run on the mediamgr thread. It answers there
 * and starts its hang-up timer there, so wcall_end, ecall_close and
 * peerflow_close ran on the mediamgr thread. The callee's peerflow was
 * allocated by wcall_recv_msg on the main thread, so timer_stats (and
 * GetStats(pf->netStatsCb)) runs on the main thread. If GetStats reaches
 * the webrtc thread between Close() and the release of the
 * PeerConnection, the stats are delivered to the deleted callback.
 *
 * The incoming handler now runs on the main thread in WCALL_MODE_DIRECT
 * too, and the test checks that the hang-up does. A stats request can
 * still be in flight on the webrtc thread when the call ends.
 *
 * The window: timer_stats is already running when peerflow_close calls
 * tmr_cancel, so it isn't stopped and goes on to GetStats(netStatsCb).
 * With audio only, timer_stats takes far less than a millisecond of its
 * 1 s period, so random hang-ups hardly ever hit it (sftloader hits it
 * by load). This test does the same with several 1:1 calls between
 * in-process clients at once, each hung up by the callee a few ms around
 * a tick of the callee's stats timer, round after round. A crash fails the test. Freed memory is often still
 * intact, so run it with MallocScribble=1 (macOS) or under ASan to make
 * the use-after-free fault where it happens:
 *
 *   MallocScribble=1 ./ztest-slow --gtest_filter=StatsClose.*
 *
 * STATS_CLOSE_PAIRS (default 16) and STATS_CLOSE_ROUNDS (default 16)
 * override the number of parallel calls and of calls per pair.
 */

#include <atomic>
#include <cstdlib>
#include <vector>
#include <pthread.h>
#include <re.h>
#include <avs.h>
#include <avs_wcall.h>
#include <avs_audio_io.h>
#include <gtest/gtest.h>
#include "ztest.h"

namespace {

/* The callee's peerflow starts its 1 s stats timer (TMR_STATS_INTERVAL in
 * peerflow.cpp) when wcall_recv_msg hands it the SETUP. The callee hangs
 * up SC_END_TICKS periods later, SC_END_SPREAD_MS around the tick, to
 * hang up while timer_stats runs on the main thread. */
#define SC_STATS_MS      1000
#define SC_END_TICKS        2
#define SC_END_SPREAD_MS    8
#define SC_NEXT_ROUND_MS  300
#define SC_PAIRS           16
#define SC_ROUNDS          16

enum {
	SC_MQ_DELIVER = 1,
	SC_MQ_START,
	SC_MQ_ROUND_DONE,
};

struct ScCtx;
struct Pair;

struct Peer {
	Pair *pair;
	char userid[32];
	char clientid[32];
	WUSER_HANDLE wuser = WUSER_INVALID_HANDLE;
	std::atomic<bool> ready{false};
	std::atomic<bool> estab{false};
	std::atomic<bool> closed{false};
};

struct Pair {
	ScCtx *ctx;
	char convid[32];
	Peer caller;
	Peer callee;
	struct tmr tmr_next;        /* main thread */
	struct tmr tmr_end;         /* main thread */
	int round = 0;              /* main thread */
	int estabs = 0;             /* main thread */
	int idx = 0;
	std::atomic<uint64_t> t_alloc{0}; /* callee's stats timer started */
	std::atomic<bool> started{false};
	std::atomic<int> main_ends{0};
};

struct ScCtx {
	std::vector<Pair *> pairs;
	struct mqueue *mq = NULL;   /* runs on the main thread */
	int rounds = SC_ROUNDS;
	int pairs_done = 0;         /* main thread */
	pthread_t main_tid;
};

struct Envelope {
	Pair *pair;
	WUSER_HANDLE to;
	uint8_t *data;
	size_t len;
	char *userid;
	char *clientid;
};

static void env_destructor(void *arg)
{
	struct Envelope *env = (struct Envelope *)arg;

	mem_deref(env->data);
	mem_deref(env->userid);
	mem_deref(env->clientid);
}

static Peer *other(Peer *p)
{
	return p == &p->pair->caller ? &p->pair->callee : &p->pair->caller;
}

/* Any thread: hand the message to the main thread, which feeds it to the
 * other client, the way a backend would. */
static int send_handler(void *ctx, const char *convid,
			const char *userid_self, const char *clientid_self,
			const char *userid_dest, const char *clientid_dest,
			const uint8_t *data, size_t len, int transient,
			int my_clients_only, void *arg)
{
	Peer *p = (Peer *)arg;
	struct Envelope *env;

	(void)convid;
	(void)userid_dest;
	(void)clientid_dest;
	(void)transient;
	(void)my_clients_only;

	wcall_resp(p->wuser, 200, "", ctx);

	env = (struct Envelope *)mem_zalloc(sizeof(*env), env_destructor);
	if (!env)
		return ENOMEM;

	env->pair = p->pair;
	env->to = other(p)->wuser;
	env->data = (uint8_t *)mem_alloc(len, NULL);
	if (env->data)
		memcpy(env->data, data, len);
	env->len = len;
	str_dup(&env->userid, userid_self);
	str_dup(&env->clientid, clientid_self);

	return mqueue_push(p->pair->ctx->mq, SC_MQ_DELIVER, env);
}

static void ready_handler(int version, void *arg)
{
	Peer *p = (Peer *)arg;
	Pair *pair = p->pair;

	(void)version;

	p->ready = true;
	if (pair->caller.ready && pair->callee.ready
	    && !pair->started.exchange(true))
		mqueue_push(pair->ctx->mq, SC_MQ_START, pair);
}

/* Callee side, on the thread the callee answered on (as sftloader's
 * end_timeout) */
static void end_timeout(void *arg)
{
	Pair *pair = (Pair *)arg;

	if (pthread_equal(pthread_self(), pair->ctx->main_tid))
		pair->main_ends++;

	wcall_end(pair->callee.wuser, pair->convid);
}

/* Marshalled from the mediamgr thread to the main thread. Like
 * sftloader: answer, and start the hang-up timer, on this thread. */
static void incoming_handler(const char *convid, uint32_t msg_time,
			     const char *userid, const char *clientid,
			     int video_call, int should_ring, int conv_type,
			     void *arg)
{
	Peer *p = (Peer *)arg;
	Pair *pair = p->pair;
	uint64_t delay;

	(void)msg_time;
	(void)userid;
	(void)clientid;
	(void)video_call;
	(void)should_ring;
	(void)conv_type;

	/* From -2 ms to SC_END_SPREAD_MS - 3 ms around the tick, a
	 * different one for each pair and round */
	{
		const uint64_t now = tmr_jiffies();
		const int off = (pair->round * 3 + pair->idx)
			% SC_END_SPREAD_MS - 2;
		const uint64_t at = pair->t_alloc
			+ SC_END_TICKS * SC_STATS_MS + off;

		delay = at > now ? at - now : 0;
	}

	wcall_answer(p->wuser, convid, WCALL_CALL_TYPE_NORMAL, 0);
	tmr_start(&pair->tmr_end, delay, end_timeout, pair);
}

static void estab_handler(const char *convid, const char *userid,
			  const char *clientid, void *arg)
{
	Peer *p = (Peer *)arg;

	(void)convid;
	(void)userid;
	(void)clientid;

	p->estab = true;
}

static void close_handler(int reason, const char *convid, uint32_t msg_time,
			  const char *userid, const char *clientid, void *arg)
{
	Peer *p = (Peer *)arg;
	Pair *pair = p->pair;

	(void)reason;
	(void)convid;
	(void)msg_time;
	(void)userid;
	(void)clientid;

	/* Only once per round, by whichever side closes last */
	if (!p->closed.exchange(true) && other(p)->closed)
		mqueue_push(pair->ctx->mq, SC_MQ_ROUND_DONE, pair);
}

static int config_req_handler(WUSER_HANDLE wuser, void *arg)
{
	(void)arg;

	wcall_config_update(wuser, 0, "{}");

	return 0;
}

static void start_round(void *arg)
{
	Pair *pair = (Pair *)arg;
	int err;

	pair->caller.estab = false;
	pair->callee.estab = false;
	pair->caller.closed = false;
	pair->callee.closed = false;
	pair->t_alloc = 0;

	err = wcall_start(pair->caller.wuser, pair->convid,
			  WCALL_CALL_TYPE_NORMAL, WCALL_CONV_TYPE_ONEONONE,
			  0, 0);
	if (err) {
		warning("statsclose: %s: wcall_start failed (%m)\n",
			pair->convid, err);
		re_cancel();
	}
}

static void mq_handler(int id, void *data, void *arg)
{
	ScCtx *ctx = (ScCtx *)arg;

	switch (id) {

	case SC_MQ_DELIVER: {
		struct Envelope *env = (struct Envelope *)data;
		const uint32_t now = (uint32_t)time(NULL);
		Pair *pair = env->pair;

		/* The SETUP allocates the callee's peerflow */
		if (env->to == pair->callee.wuser && !pair->t_alloc)
			pair->t_alloc = tmr_jiffies();

		wcall_recv_msg(env->to, env->data, env->len, now, now,
			       env->pair->convid, env->userid, env->clientid,
			       WCALL_CONV_TYPE_ONEONONE, false);
		mem_deref(env);
		break;
	}

	case SC_MQ_START:
		start_round(data);
		break;

	case SC_MQ_ROUND_DONE: {
		Pair *pair = (Pair *)data;

		if (pair->caller.estab && pair->callee.estab)
			pair->estabs++;
		pair->round++;
		info("statsclose: %s: round %d/%d done\n",
		     pair->convid, pair->round, ctx->rounds);
		if (pair->round < ctx->rounds) {
			tmr_start(&pair->tmr_next, SC_NEXT_ROUND_MS,
				  start_round, pair);
		}
		else if (++ctx->pairs_done == (int)ctx->pairs.size()) {
			re_cancel();
		}
		break;
	}
	}
}

static WUSER_HANDLE create_peer(Peer *p)
{
	return wcall_create_ex(p->userid, p->clientid,
			       1, /* use the mediamgr, as wcall_create does */
			       "voe",
			       ready_handler,
			       send_handler,
			       NULL,
			       incoming_handler,
			       NULL,
			       NULL,
			       estab_handler,
			       close_handler,
			       NULL,
			       config_req_handler,
			       NULL,
			       NULL,
			       p);
}

static int env_int(const char *name, int def)
{
	const char *v = getenv(name);

	return v && atoi(v) > 0 ? atoi(v) : def;
}

class StatsClose : public ::testing::Test {
public:
	void SetUp() override
	{
		int err;

		err = ztest_set_ulimit(1024);
		ASSERT_EQ(0, err);

		/* Fake audio device with a sine tone instead of the real
		 * mic and speakers (as sftloader). The device is kept for
		 * the rest of the process. */
		avs_init(AVS_FLAG_AUDIO_TEST);
		audio_io_enable_sine();

		err = flowmgr_init("audummy");
		ASSERT_EQ(0, err);

		msystem_enable_kase(flowmgr_msystem(), true);

		err = wcall_init(0);
		ASSERT_EQ(0, err);

		/* As sftloader */
		wcall_set_mode(WCALL_MODE_DIRECT);
	}

	void TearDown() override
	{
		wcall_set_mode(WCALL_MODE_MARSHAL);
		wcall_close();
		flowmgr_close();
		avs_init(0);
	}
};

} /* namespace */

TEST_F(StatsClose, end_call_while_stats_pending)
{
	ScCtx ctx;
	const int npairs = env_int("STATS_CLOSE_PAIRS", SC_PAIRS);
	int err;

#if 0
	log_set_min_level(LOG_LEVEL_INFO);
	log_enable_stderr(true);
#endif

	ctx.rounds = env_int("STATS_CLOSE_ROUNDS", SC_ROUNDS);
	ctx.main_tid = pthread_self();

	err = mqueue_alloc(&ctx.mq, mq_handler, &ctx);
	ASSERT_EQ(0, err);

	for (int i = 0; i < npairs; i++) {
		Pair *pair = new Pair();

		pair->ctx = &ctx;
		pair->idx = i;
		tmr_init(&pair->tmr_next);
		tmr_init(&pair->tmr_end);
		re_snprintf(pair->convid, sizeof(pair->convid),
			    "statsclose-%d", i);

		pair->caller.pair = pair;
		re_snprintf(pair->caller.userid, sizeof(pair->caller.userid),
			    "caller-%d", i);
		re_snprintf(pair->caller.clientid,
			    sizeof(pair->caller.clientid), "c4ll3r%d", i);

		pair->callee.pair = pair;
		re_snprintf(pair->callee.userid, sizeof(pair->callee.userid),
			    "callee-%d", i);
		re_snprintf(pair->callee.clientid,
			    sizeof(pair->callee.clientid), "c4ll33%d", i);

		ctx.pairs.push_back(pair);

		pair->callee.wuser = create_peer(&pair->callee);
		ASSERT_NE(WUSER_INVALID_HANDLE, pair->callee.wuser);
		pair->caller.wuser = create_peer(&pair->caller);
		ASSERT_NE(WUSER_INVALID_HANDLE, pair->caller.wuser);
	}

	/* About 3-4 s per round */
	err = re_main_wait(ctx.rounds * 8000 + 10000);

	for (Pair *pair : ctx.pairs) {
		tmr_cancel(&pair->tmr_next);
		wcall_destroy(pair->caller.wuser);
		wcall_destroy(pair->callee.wuser);
	}
	mem_deref(ctx.mq);

	ASSERT_EQ(0, err);
	for (Pair *pair : ctx.pairs) {
		EXPECT_EQ(ctx.rounds, pair->round) << pair->convid;
		EXPECT_EQ(ctx.rounds, pair->estabs) << pair->convid;
		/* The incoming handler, and so the hang-up, must run on
		 * the main thread, not the mediamgr thread */
		EXPECT_EQ(ctx.rounds, pair->main_ends.load())
			<< pair->convid;
		delete pair;
	}
}
