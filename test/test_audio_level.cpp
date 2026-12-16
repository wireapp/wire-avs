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

#include <re.h>
extern "C" {
#include "avs_audio_level.h"
}

#include <gtest/gtest.h>


TEST(audio_level, held_over_pause)
{
	const uint64_t t0 = 100000;
	uint8_t held = 0;

	/* Heard: the peak is reported and kept */
	ASSERT_EQ(40, audio_level_held(40, &held, t0, t0));
	ASSERT_EQ(40, held);

	/* Pause between words: the last peak is held */
	ASSERT_EQ(40, audio_level_held(0, &held, t0, t0 + 500));
	ASSERT_EQ(40, audio_level_held(0, &held,
				       t0, t0 + AUDIO_LEVEL_NOW_HOLD_MS - 1));

	/* Heard again: the new peak replaces the held one */
	ASSERT_EQ(20, audio_level_held(20, &held, t0 + 1000, t0 + 1000));
	ASSERT_EQ(20, audio_level_held(0, &held, t0 + 1000, t0 + 1500));

	/* Silent for the hold time: dropped */
	ASSERT_EQ(0, audio_level_held(0, &held,
				      t0 + 1000,
				      t0 + 1000 + AUDIO_LEVEL_NOW_HOLD_MS));
	ASSERT_EQ(0, held);
}


TEST(audio_level, never_heard)
{
	uint8_t held = 0;

	ASSERT_EQ(0, audio_level_held(0, &held, 0, 5000));
	ASSERT_EQ(0, audio_level_smooth_since(0, 5000));
}


TEST(audio_level, smooth_counts_down)
{
	const uint64_t t0 = 100000;

	ASSERT_EQ(AUDIO_LEVEL_CEIL, audio_level_smooth_since(t0, t0));
	ASSERT_EQ(AUDIO_LEVEL_CEIL / 2,
		  audio_level_smooth_since(t0, t0 + AUDIO_LEVEL_HOLD_MS / 2));
	ASSERT_EQ(0, audio_level_smooth_since(t0, t0 + AUDIO_LEVEL_HOLD_MS));
}
