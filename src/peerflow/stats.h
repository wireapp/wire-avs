
/*
* Wire
* Copyright (C) 2016 Wire Swiss GmbH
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

#ifndef STATS_H
#define STATS_H

#include "api/make_ref_counted.h"
#include "api/stats/rtc_stats_collector_callback.h"
#include "api/stats/rtcstats_objects.h"

#include "re.h"
#include "peerflow.h"

namespace wire {

class CallStatsCallback : public webrtc::RTCStatsCollectorCallback
{
public:
	CallStatsCallback(struct peerflow *pf) :
		pf_(pf)
	{
	}

	virtual ~CallStatsCallback()
	{
	}

	void OnStatsDelivered(
		const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report)
	{
		info("peerflow(%p): stats: %s\n", pf_, report->ToJson().c_str());
	}

	void AddRef() const {
	}

	virtual webrtc::RefCountReleaseStatus Release() const {
		return webrtc::RefCountReleaseStatus::kDroppedLastRef;
	}

private:
	struct peerflow *pf_;
};

/* Reference counted: create with webrtc::make_ref_counted. webrtc keeps
 * a reference while a GetStats request is pending, which can outlive the
 * peerflow; setActive(false) before the peerflow goes away stops it from
 * touching the stats.
 */
class NetStatsCallback : public webrtc::RTCStatsCollectorCallback
{
public:
	NetStatsCallback(struct peerflow* pf, struct avs_stats *stats) :
		pf_(pf),
		stats_(stats),
		active_(true)
	{
		lock_alloc(&lock_);
	}

	virtual ~NetStatsCallback()
	{
		setActive(false);
		mem_deref(lock_);
	}

	void setActive(bool active)
	{
		lock_write_get(lock_);
		active_ = active;
		lock_rel(lock_);
	}

	void OnStatsDelivered(
		const webrtc::scoped_refptr<const webrtc::RTCStatsReport>& report)
	{
		std::string rstr = report->ToJson();
		const char *report_json = rstr.c_str();

		lock_write_get(lock_);		
		if (active_) {
			stats_update(stats_, report_json);
		}
		lock_rel(lock_);
	}

private:
	struct peerflow* pf_;
	struct avs_stats *stats_;
	bool active_;
	struct lock *lock_;
};

}

#endif

