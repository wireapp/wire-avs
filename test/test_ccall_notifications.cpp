/*
 * Wire
 * Copyright (C) 2026 Wire Swiss GmbH
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <re.h>
#include <avs.h>
#include <avs_wcall.h>
#include <gtest/gtest.h>

extern "C" {
#include "../src/ccall/ccall.h"
}

TEST(NotificationStates, legacy_false_cannot_report_success)
{
	EXPECT_EQ(0, WCALL_NOTIFICATIONS_NOT_PROCESSING);
	EXPECT_EQ(1, WCALL_NOTIFICATIONS_PROCESSING);
	EXPECT_EQ(2, WCALL_NOTIFICATIONS_COMPLETE);
}

class CcallNotifications : public ::testing::Test {
protected:
	struct ecall_conf conf = {};
	struct ccall *call = nullptr;
	unsigned close_count = 0;

	void SetUp() override
	{
		ASSERT_EQ(0, ccall_alloc(&call, &conf, "conversation",
					"self", "device", false, false));
		call->icall.closeh = closed;
		call->icall.arg = this;
	}

	void TearDown() override
	{
		mem_deref(call);
	}

	static void closed(struct icall *, int, struct icall_metrics *,
			   uint32_t, const char *, const char *, void *arg)
	{
		++static_cast<CcallNotifications *>(arg)->close_count;
	}

	void receive_check(uint32_t age, bool response = true)
	{
		struct econn_message msg = {};
		uint8_t secret[CCALL_SECRET_LEN] = {};
		msg.msg_type = ECONN_CONF_CHECK;
		msg.resp = response;
		msg.age = age;
		msg.u.confcheck.timestamp = 1;
		msg.u.confcheck.sft_url = const_cast<char *>("https://sft.example");
		msg.u.confcheck.secret = secret;
		msg.u.confcheck.secretlen = sizeof(secret);
		ASSERT_EQ(0, ccall_msg_recv(&call->icall, 1000, 1000 - age,
					   "other", "other-device", &msg));
	}
};

TEST_F(CcallNotifications, stale_call_closes_only_after_successful_sync)
{
	receive_check(100);
	ASSERT_EQ(CCALL_STATE_INCOMING, call->state);
	ccall_set_background(&call->icall, true);
	ccall_set_background(&call->icall, false);
	EXPECT_FALSE(tmr_isrunning(&call->tmr_ongoing));
	EXPECT_EQ(0u, close_count);

	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_EQ(1u, close_count);
	EXPECT_EQ(CCALL_STATE_IDLE, call->state);
	EXPECT_FALSE(tmr_isrunning(&call->tmr_ongoing));
}

TEST_F(CcallNotifications, processing_keeps_stale_call_pending)
{
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_PROCESSING);
	receive_check(100);
	ccall_set_background(&call->icall, false);
	/* Repeated processing notifications must not resume the timer. */
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_PROCESSING);
	EXPECT_EQ(0u, close_count);
	EXPECT_EQ(CCALL_STATE_INCOMING, call->state);
	EXPECT_FALSE(tmr_isrunning(&call->tmr_ongoing));

	receive_check(0);
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_EQ(0u, close_count);
	EXPECT_GT(tmr_get_expire(&call->tmr_ongoing), 89000u);
}

TEST_F(CcallNotifications, short_disconnect_retains_recent_evidence)
{
	receive_check(40);
	const uint64_t deadline = call->ongoing_deadline;
	ccall_set_background(&call->icall, true);
	ccall_set_background(&call->icall, true);
	ccall_set_background(&call->icall, false);
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	ccall_set_background(&call->icall, false);
	EXPECT_EQ(deadline, call->ongoing_deadline);
	EXPECT_EQ(0u, close_count);
	EXPECT_GT(tmr_get_expire(&call->tmr_ongoing), 49000u);
	EXPECT_LE(tmr_get_expire(&call->tmr_ongoing), 50000u);
}

TEST_F(CcallNotifications, older_replay_does_not_extend_newer_evidence)
{
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_PROCESSING);
	receive_check(10);
	const uint64_t deadline = call->ongoing_deadline;
	receive_check(80);
	EXPECT_EQ(deadline, call->ongoing_deadline);
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_GT(tmr_get_expire(&call->tmr_ongoing), 79000u);
	EXPECT_LE(tmr_get_expire(&call->tmr_ongoing), 80000u);
}

TEST_F(CcallNotifications, outdated_messages_and_requests_do_not_refresh_call)
{
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_PROCESSING);
	receive_check(100);
	const uint64_t deadline = call->ongoing_deadline;
	receive_check(120);
	receive_check(0, false);
	EXPECT_EQ(deadline, call->ongoing_deadline);
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_EQ(1u, close_count);
}

TEST_F(CcallNotifications, sync_does_not_close_joined_call)
{
	receive_check(100);
	call->state = CCALL_STATE_ACTIVE;
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_PROCESSING);
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_EQ(0u, close_count);
	EXPECT_EQ(CCALL_STATE_ACTIVE, call->state);
}

TEST_F(CcallNotifications, successful_sync_in_background_waits_for_foreground)
{
	ccall_set_background(&call->icall, true);
	receive_check(100);
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_EQ(0u, close_count);
	EXPECT_FALSE(tmr_isrunning(&call->tmr_ongoing));

	ccall_set_background(&call->icall, false);
	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_EQ(1u, close_count);
}

TEST_F(CcallNotifications, legacy_false_resumes_full_timeout)
{
	ccall_process_notifications(&call->icall, 1);
	receive_check(100);
	ccall_process_notifications(&call->icall, 0);
	EXPECT_EQ(0u, close_count);
	EXPECT_EQ(CCALL_STATE_INCOMING, call->state);
	ASSERT_TRUE(tmr_isrunning(&call->tmr_ongoing));
	EXPECT_GT(tmr_get_expire(&call->tmr_ongoing), 89000u);
	EXPECT_LE(tmr_get_expire(&call->tmr_ongoing), 90000u);

	/* Exercise the callback that will run when the fallback timer expires. */
	tmr_h *handler = call->tmr_ongoing.th;
	tmr_cancel(&call->tmr_ongoing);
	handler(call);
	EXPECT_EQ(1u, close_count);
	EXPECT_EQ(CCALL_STATE_IDLE, call->state);
}

TEST_F(CcallNotifications, legacy_false_in_background_starts_timeout_on_foreground)
{
	ccall_set_background(&call->icall, true);
	ccall_process_notifications(&call->icall, 1);
	receive_check(100);
	ccall_process_notifications(&call->icall, 0);
	EXPECT_EQ(0u, close_count);
	EXPECT_FALSE(tmr_isrunning(&call->tmr_ongoing));

	ccall_set_background(&call->icall, false);
	EXPECT_GT(tmr_get_expire(&call->tmr_ongoing), 89000u);
	EXPECT_EQ(0u, close_count);
}

TEST_F(CcallNotifications, complete_after_legacy_false_still_checks_message_age)
{
	ccall_process_notifications(&call->icall, 1);
	receive_check(100);
	const uint64_t deadline = call->ongoing_deadline;
	ccall_process_notifications(&call->icall, 0);
	EXPECT_EQ(deadline, call->ongoing_deadline);
	EXPECT_EQ(0u, close_count);

	ccall_process_notifications(&call->icall, WCALL_NOTIFICATIONS_COMPLETE);
	EXPECT_EQ(1u, close_count);
}
