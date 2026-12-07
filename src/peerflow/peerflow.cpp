/*
* Wire
* Copyright (C) 2019 Wire Swiss GmbH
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

#include <stdio.h>
#ifdef __cplusplus
extern "C" {
#endif

#include <re.h>
#include <avs.h>
#include <avs_version.h>
#include <avs_audio_io.h>
#include <avs_audio_level.h>
#include <avs_pstn.h>
	
#ifdef __cplusplus
}
#endif

#include "api/scoped_refptr.h"
#include "api/enable_media.h"
#include "api/environment/environment_factory.h"
#include "api/peer_connection_interface.h"
#include "api/audio_codecs/builtin_audio_decoder_factory.h"
#include "api/audio_codecs/builtin_audio_encoder_factory.h"
#include "api/video_codecs/builtin_video_decoder_factory.h"
#include "api/video_codecs/builtin_video_encoder_factory.h"
#include "api/video_codecs/video_decoder_factory_template.h"
#include "api/video_codecs/video_decoder_factory_template_libvpx_vp8_adapter.h"
#include "api/video_codecs/video_encoder_factory_template.h"
#include "api/video_codecs/video_encoder_factory_template_libvpx_vp8_adapter.h"
#include "api/create_modular_peer_connection_factory.h"
#include "api/media_stream_interface.h"
#include "api/data_channel_interface.h"
#include "api/task_queue/default_task_queue_factory.h"
#include "api/field_trials_view.h"
#include "modules/audio_processing/include/audio_processing.h"
#include "api/rtc_event_log/rtc_event_log_factory.h"
#include "rtc_base/crypto_random.h"
#include "rtc_base/logging.h"
#include "rtc_base/physical_socket_server.h"
#include "media/engine/webrtc_media_engine.h"
#include "system_wrappers/include/clock.h"

#include "modules/video_capture/video_capture_factory.h"

#include "p2p/client/basic_port_allocator.h"

#ifdef ANDROID
#include <android/log.h>
#include "sdk/android/native_api/audio_device_module/audio_device_android.h"
#endif

#include "capture_source.h"
#include "cbr_detector_local.h"
#include "cbr_detector_remote.h"
#include "frame_encryptor_wrapper.h"
#include "frame_decryptor_wrapper.h"
#include "video_renderer.h"
#include "stats.h"
#include "recv_delay.h"
#include "audio_encoders.h"

#include "src/audio_io/pstn/pstn_audiodevice.h"
#include "src/audio_io/record/record_audiodevice.h"

#include <avs_peerflow.h>

#include "peerflow.h"

#define TMR_STATS_INTERVAL       1000
#define TMR_AULEVEL_INTERVAL      200
#define AULEVEL_SOURCE_MAX_AGE    500
#define TMR_CBR_INTERVAL         2500
/* After the connection failed, wait this long for it to come back before
 * restarting. On a congested link it did come back 11 to 27 s after
 * failing, while a restart can't finish there: its UPDATE and the answer
 * go over the same link, and the call ends when it times out. Leaving
 * failed (a candidate pair works again) holds the restart off until it
 * fails again, but not past TMR_RESTART_MAX after the first failure.
 */
#define TMR_RESTART_INTERVAL    15000
#define TMR_RESTART_MAX         60000
#define TMR_GATHER_TIMEOUT       2000
#define TMR_NOCAND_TIMEOUT       1500

#define DOUBLE_ENCRYPTION 1


#define SCALABILITY_MODE "L1T1"

#define RID_HI "h"
#define RID_LO "l"
#define VIDEO_BITRATE_HI (1000 * 1024)
#define VIDEO_BITRATE_LO (250 * 1024)

static struct {
	std::unique_ptr<webrtc::Thread> thread;
	webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> pc_factory;
	bool initialized;

	struct {
		struct lock *lock;
		struct mqueue *q;
		struct list l;
	} mq;
	
	struct lock *lock;
	struct list pfl;

	class LogSink *logsink;	

	struct {
		bool muted;
	} audio;

	struct {
		webrtc::scoped_refptr<wire::CaptureSource> src;
	} video;

#if PC_STANDALONE
	struct dnsc *dnsc;
	struct http_cli *http_cli;
#endif
} g_pf = {
	.initialized = false,
	.lock = NULL,
	.pfl = LIST_INIT,
	.audio = {
		  .muted = false,
	},
#if  PC_STANDALONE
	.dnsc = NULL,
	.http_cli = NULL,
#endif
};


struct peerflow {
	struct iflow iflow;
	char *msys_name;
	char *convid;
	char *userid_self;
	char *clientid_self;
	struct conf_member *cm; /* member for 1/1 conv */

	enum icall_call_type call_type;
	enum icall_conv_type conv_type;

	bool gathered;
	enum icall_vstate vstate;
	size_t ncands;

	int bwe_cap;       /* wcall_set_loss_params max_bitrate at creation */
	bool bwe_capped;   /* the cap is applied (no video) */
	bool plain;        /* sdp_audio_plain at creation: as release-10.5 */
	bool ice_slow;     /* weak ICE checks slowed down: RTT high,
			      bandwidth estimate low or audio played late */
	uint32_t red_id;   /* adaptive RED state (RedState), in the opus fmtp */
	wire::RecvDelay *recv_delay;

	webrtc::scoped_refptr<webrtc::PeerConnectionInterface> peerConn;

	webrtc::PeerConnectionInterface::RTCConfiguration *config;
	webrtc::PeerConnectionInterface:: RTCOfferAnswerOptions *offerOptions;
	webrtc::PeerConnectionInterface:: RTCOfferAnswerOptions *answerOptions;

	webrtc::PeerConnectionObserver *observer;
	webrtc::CreateSessionDescriptionObserver *sdpObserver;
	webrtc::CreateSessionDescriptionObserver *addDecoderSdpObserver;
	webrtc::scoped_refptr<webrtc::SetRemoteDescriptionObserverInterface> sdpRemoteObserver;
	webrtc::scoped_refptr<webrtc::SetLocalDescriptionObserverInterface> offerObserver;
	webrtc::scoped_refptr<webrtc::SetLocalDescriptionObserverInterface> answerObserver;
	webrtc::scoped_refptr<webrtc::SetLocalDescriptionObserverInterface> decoderAnswerObserver;
	webrtc::RtpReceiverObserverInterface *rtpObserver;
	
	webrtc::scoped_refptr<webrtc::RtpSenderInterface> rtpSender;

	struct keystore *keystore;

	webrtc::scoped_refptr<wire::CbrDetectorLocal> cbr_det_local;
	webrtc::scoped_refptr<wire::CbrDetectorRemote> cbr_det_remote;
	struct tmr tmr_cbr;
	struct tmr tmr_restart;
	uint64_t restart_deadline; /* restart by then (jiffies), 0: none */
	struct tmr tmr_nocand;

	struct {
		webrtc::scoped_refptr<webrtc::AudioSourceInterface> source;
		webrtc::scoped_refptr<webrtc::AudioTrackInterface> track;

		
		bool local_cbr;
		bool remote_cbr;
	} audio;

	struct {
		webrtc::scoped_refptr<webrtc::VideoTrackInterface>	track;
		struct list renderl;
		bool negotiated;
		webrtc::scoped_refptr<wire::FrameEncryptor> encryptor;
		uint32_t ssrc;
	} video;

	struct {
		webrtc::scoped_refptr<webrtc::DataChannelInterface> ch;
		webrtc::DataChannelObserver *observer;

	} dc;

	struct avs_stats *stats;

	/* conf members */
	struct {
		struct list list;
		struct lock *lock;
	} cml;

	char *userid_remote;
	char *clientid_remote;

	struct le le;

	struct tmr tmr_stats;
	struct tmr tmr_aulevel;
	struct tmr tmr_gather;
	webrtc::scoped_refptr<wire::NetStatsCallback> netStatsCb;
	std::string remoteSdp;
	bool selective_audio;
	bool selective_video;
	bool sdp_needs_munging;

	char *rec_path;
	char *play_path;
	/* Registered PSTN adm: the reference keeps it alive until it
	 * is unregistered, as wireaudio may call into it until then
	 */
	webrtc::scoped_refptr<webrtc::pstn_audiodevice> pstn_adm;
};


static std::unique_ptr<webrtc::SessionDescriptionInterface> sdp_interface(const char *sdp,
									  webrtc::SdpType type);

static void pf_norelay_handler(bool local, void *arg);


enum {
      MQ_PC_ALLOC          = 0x01,
      MQ_PC_ESTAB          = 0x02,
      MQ_PC_CLOSE          = 0x03,
      MQ_PC_GATHER         = 0x04,
      MQ_PC_RESTART_NOW    = 0x05,
      MQ_PC_RESTART_DELAY  = 0x06,
      MQ_PC_RESTART_CANCEL = 0x07,
      MQ_PC_GATHER_DELAY   = 0x08,
      MQ_PC_RESTART_HOLD   = 0x09,

      MQ_DC_ESTAB          = 0x10,
      MQ_DC_OPEN           = 0x11,
      MQ_DC_CLOSE          = 0x12,
      MQ_DC_DATA           = 0x13,
      
      MQ_HTTP_SEND         = 0x20,

      MQ_INTERNAL_SET_MUTE = 0x30,
};


struct mq_data {
	struct peerflow *pf;
	int id;
	struct le le;
	bool handled;

	union {
		struct {
			int err;
		} close;

		struct {
			char *sdp;
			char *type;
		} gather;

		struct {
			int id;
			char *label;
		} dcestab;
		
		struct {
			int id;
			struct mbuf *mb;
		} dcdata;
	} u;
};


static bool valid_pf(struct peerflow *pf)
{
	bool found = false;
	struct le *le;

	if (!pf)
		return false;
	
	for(le = g_pf.pfl.head; !found && le; le = le->next) {
		found = le->data == pf;
	}

	return found;
}


static const char *signal_state_name(
	webrtc::PeerConnectionInterface::SignalingState state)
{
	switch(state) {
	case webrtc::PeerConnectionInterface::kStable:
		return "Stable";
		
	case webrtc::PeerConnectionInterface::kHaveLocalOffer:
		return "HaveLocalOffer";

	case webrtc::PeerConnectionInterface::kHaveLocalPrAnswer:
		return "HaveLocalPrAnswer";

	case webrtc::PeerConnectionInterface::kHaveRemoteOffer:
		return "HaveRemoteOffer";

	case webrtc::PeerConnectionInterface::kHaveRemotePrAnswer:
		return "HaveRemotePrAnswer";

	case webrtc::PeerConnectionInterface::kClosed:
		return "Closed";

	default:
		return "???";
	}
}


static const char *gathering_state_name(
	webrtc::PeerConnectionInterface::IceGatheringState state)
{
	switch(state) {
		
	case webrtc::PeerConnectionInterface::kIceGatheringNew:
		return "New";

	case webrtc::PeerConnectionInterface::kIceGatheringGathering:
		return "Gathering";
		
	case webrtc::PeerConnectionInterface::kIceGatheringComplete:
		return "Complete";

	default:
		return "???";
	}
}

const char *ice_connection_state_name(
	webrtc::PeerConnectionInterface::IceConnectionState state)
{	
	switch(state) {
	case webrtc::PeerConnectionInterface::kIceConnectionNew:
		return "New";

	case webrtc::PeerConnectionInterface::kIceConnectionChecking:
		return "Checking";

	case webrtc::PeerConnectionInterface::kIceConnectionConnected:
		return "Connected";
		
	case webrtc::PeerConnectionInterface::kIceConnectionCompleted:
		return "Completed";

	case webrtc::PeerConnectionInterface::kIceConnectionFailed:
		return "Failed";
		
	case webrtc::PeerConnectionInterface::kIceConnectionDisconnected:
		return "Disconnected";

	case webrtc::PeerConnectionInterface::kIceConnectionClosed:
		return "Closed";

	case webrtc::PeerConnectionInterface::kIceConnectionMax:
		return "Max";
		
	default:
		return "???";
	}
}

static const char *connection_state_name(
	webrtc::PeerConnectionInterface::PeerConnectionState state)
{
	switch(state) {
	case webrtc::PeerConnectionInterface::PeerConnectionState::kNew:
		return "New";

	case webrtc::PeerConnectionInterface::PeerConnectionState::kConnecting:
		return "Connecting";

	case webrtc::PeerConnectionInterface::PeerConnectionState::kConnected:
		return "Connected";

	case webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected:
		return "Disconnected";

	case webrtc::PeerConnectionInterface::PeerConnectionState::kFailed:
		return "Failed";

	case webrtc::PeerConnectionInterface::PeerConnectionState::kClosed:
		return "Closed";

	default:
		return "???";
	}
}


class WireFieldTrials : public webrtc::FieldTrialsView {
public:
	WireFieldTrials() {
		// Explicitly enable webrtc features
		trials_["WebRTC-GenericDescriptorAdvertised"] = "Enabled";
		trials_["WebRTC-GenericDescriptor"] = "Enabled";
		trials_["WebRTC-DependencyDescriptorAdvertised"] = "Enabled";
		trials_["WebRTC-DependencyDescriptor"] = "Enabled";

		// Adaptive ptime: opus's audio network adaptor lengthens
		// the frames (up to the SDP maxptime) when the bandwidth
		// estimate leaves less than 16 kbps of payload after the
		// headers, so a narrow link spends less on headers. The
		// shortest frame is the SDP minptime (see sdp.c).
		// use_slow_adaptation:false makes it follow the target
		// itself, not the target smoothed over 4 x the BWE period
		// (8-200 s), which kept short frames for tens of seconds
		// while the queue built on a collapsing link.
		trials_["WebRTC-Audio-AdaptivePtime"] =
			"enabled:true,use_slow_adaptation:false";

		// When the selected pair moves to another network (e.g.
		// Wi-Fi <-> wired or cellular) the bandwidth estimate is
		// reset. By default it restarts from the start bitrate,
		// which on a narrow link sends far more than it carries
		// until the estimate collapses again. With this it
		// restarts from no more than the current target.
		trials_["WebRTC-Bwe-SafeResetOnRouteChange"] = "Enabled";
	}

	std::string Lookup(absl::string_view key_view) const override {
		std::string key = std::string(key_view);

		// Read when the RED encoder is made, so the redundancy
		// follows wcall_set_loss_params also with the shared
		// factory. Always enabled: whether RED is used at all is
		// up to the SDP (see sdp_set_loss_params).
		if (key == "WebRTC-Audio-Red-For-Opus") {
			struct sdp_loss_params lp;
			std::string val;

			sdp_get_loss_params(&lp);
			val = "Enabled-" + std::to_string(MAX(lp.red, 1));
			info("pf: field trial %s -> %s\n", key.c_str(), val.c_str());
			return val;
		}

		// Read when the call's audio send stream (and, for the
		// BWE, its congestion controller) is made: without any
		// audio or loss params, opus doesn't adapt and a network
		// change resets the estimate fully, as in release-10.5
		// (see sdp_audio_plain).
		if ((key == "WebRTC-Audio-Allocation"
		     || key == "WebRTC-Audio-AdaptivePtime"
		     || key == "WebRTC-Bwe-SafeResetOnRouteChange")
		    && sdp_audio_plain()) {
			info("pf: field trial %s off (plain audio)\n",
			     key.c_str());
			return "";
		}

		// Read when the audio send stream is made. The min lets
		// the bandwidth estimate bring opus down to its 6 kbps
		// floor: without it the allowed range is min = max =
		// maxaveragebitrate, so opus never adapts. With adaptive RED
		// the max leaves room for the copies and their RED headers
		// (at 20 ms; WebRTC adds the IP/UDP/SRTP headers), as the
		// encoder gives opus only its share while RED is on and keeps
		// opus at its own max. Without, it stays maxaveragebitrate.
		if (key == "WebRTC-Audio-Allocation") {
			struct sdp_loss_params lp;
			std::string val = "min:6kbps";
			int max_bitrate;

			sdp_get_loss_params(&lp);
			sdp_get_audio_params(NULL, &max_bitrate);
			if (lp.red > 0 && sdp_get_adaptive_red()) {
				if (max_bitrate <= 0)
					max_bitrate = 32000; /* opus default */
				val += ",max:" + std::to_string(
					(lp.red + 1) * max_bitrate
					+ (1 + 4 * lp.red) * 8 * 1000 / 20)
					+ "bps";
			}
			info("pf: field trial %s -> %s\n", key.c_str(),
			     val.c_str());
			return val;
		}

		auto it = trials_.find(key);
		std::string val = it != trials_.end() ? it->second : "";
		if (key == "WebRTC-Bwe-SafeResetOnRouteChange")
			info("pf: field trial %s -> %s\n", key.c_str(), val.c_str());
		//info("WireFieldTrials::Lookup: %s -> %s\n", key.c_str(), val.c_str());

		return val;
	}

	std::unique_ptr<webrtc::FieldTrialsView> CreateCopy() const override {
		auto copy = std::make_unique<WireFieldTrials>();
		copy->trials_ = this->trials_;
		return copy;
	}
private:
	std::map<std::string, std::string> trials_;
};


/* Opus encoder whose assumed packet loss does not go below a floor, so its
 * in-band FEC is on from the start rather than after the (with a long RTT,
 * late) loss reports. With a floor of 0 the loss passes through unchanged.
 *
 * With hold, a drop of the target from the bandwidth estimate reaches opus
 * at once, but a rise only after the target has stayed above the current
 * one for TARGET_RISE_HOLD_MS, and then only to the lowest target seen in
 * that time. Adaptive ptime picks the shortest frame length that leaves
 * 16 kbps of payload from every target it gets; on a link that holds the
 * estimate near one of those steps the frames flipped every 2 s, and each
 * shorter frame (more headers, and RED on top) overfilled the link. Opus's
 * bitrate follows the held target too. The hold is checked on every
 * encoded frame as well, so a rise is let through once its time is up even
 * when the estimate stops changing (as it does at the allocation cap).
 *
 * It also logs what drives adaptive ptime: the target bitrate from the
 * bandwidth estimate and the one passed to opus (when either moves by
 * 1 kbps or more), the per-packet overhead, and each change of the frame
 * length.
 */
#define TARGET_RISE_HOLD_MS 3000

class LossFloorEncoder : public webrtc::AudioEncoder {
public:
	LossFloorEncoder(std::unique_ptr<webrtc::AudioEncoder> enc, float floor,
			 bool hold)
		: enc_(std::move(enc)), floor_(floor), hold_(hold)
	{
		if (floor_ > 0)
			enc_->OnReceivedUplinkPacketLossFraction(floor_);
	}

	int SampleRateHz() const override { return enc_->SampleRateHz(); }
	size_t NumChannels() const override { return enc_->NumChannels(); }
	int RtpTimestampRateHz() const override {
		return enc_->RtpTimestampRateHz();
	}
	size_t Num10MsFramesInNextPacket() const override {
		return enc_->Num10MsFramesInNextPacket();
	}
	size_t Max10MsFramesInAPacket() const override {
		return enc_->Max10MsFramesInAPacket();
	}
	int GetTargetBitrate() const override {
		return enc_->GetTargetBitrate();
	}
	void Reset() override { enc_->Reset(); }
	bool SetFec(bool enable) override { return enc_->SetFec(enable); }
	bool SetDtx(bool enable) override { return enc_->SetDtx(enable); }
	bool GetDtx() const override { return enc_->GetDtx(); }
	bool SetApplication(Application app) override {
		return enc_->SetApplication(app);
	}
	void SetMaxPlaybackRate(int hz) override {
		enc_->SetMaxPlaybackRate(hz);
	}
	std::span<std::unique_ptr<webrtc::AudioEncoder>>
	ReclaimContainedEncoders() override {
		return std::span<std::unique_ptr<webrtc::AudioEncoder>>(&enc_, 1);
	}
	bool EnableAudioNetworkAdaptor(absl::string_view config) override {
		return enc_->EnableAudioNetworkAdaptor(config);
	}
	void DisableAudioNetworkAdaptor() override {
		enc_->DisableAudioNetworkAdaptor();
	}
	void OnReceivedUplinkPacketLossFraction(float fraction) override {
		enc_->OnReceivedUplinkPacketLossFraction(
			std::max(fraction, floor_));
	}
	void OnReceivedTargetAudioBitrate(int bps) override {
		enc_->OnReceivedTargetAudioBitrate(bps);
	}
	void OnReceivedUplinkBandwidth(int bps,
				       std::optional<int64_t> period_ms) override {
		update_.reset();
		period_ms_ = period_ms;
		enc_->OnReceivedUplinkBandwidth(hold_target(bps), period_ms);
	}
	void OnReceivedUplinkAllocation(
		webrtc::BitrateAllocationUpdate update) override {
		int bps = (int)update.target_bitrate.bps();

		update_ = update;
		update.target_bitrate =
			webrtc::DataRate::BitsPerSec(hold_target(bps));
		enc_->OnReceivedUplinkAllocation(update);
	}
	void OnReceivedRtt(int rtt_ms) override { enc_->OnReceivedRtt(rtt_ms); }
	void OnReceivedOverhead(size_t bytes) override {
		if (bytes != overhead_) {
			info("pf: opus: overhead %zu bytes/packet\n", bytes);
			overhead_ = bytes;
		}
		enc_->OnReceivedOverhead(bytes);
	}
	void SetReceiverFrameLengthRange(int min_ms, int max_ms) override {
		enc_->SetReceiverFrameLengthRange(min_ms, max_ms);
	}
	webrtc::ANAStats GetANAStats() const override {
		return enc_->GetANAStats();
	}
	std::optional<std::pair<webrtc::TimeDelta, webrtc::TimeDelta>>
	GetFrameLengthRange() const override {
		return enc_->GetFrameLengthRange();
	}
	std::optional<std::pair<webrtc::DataRate, webrtc::DataRate>>
	GetBitrateRange() const override {
		return enc_->GetBitrateRange();
	}

protected:
	EncodedInfo EncodeImpl(uint32_t rtp_timestamp,
			       std::span<const int16_t> audio,
			       webrtc::Buffer *encoded) override {
		EncodedInfo ei;

		/* Same task queue as the bandwidth updates */
		release_held();
		ei = enc_->Encode(rtp_timestamp, audio, encoded);

		/* Opus takes up a new frame length after a packet */
		if (ei.encoded_bytes > 0) {
			size_t ms = 10 * enc_->Num10MsFramesInNextPacket();

			if (ms != frame_ms_) {
				info("pf: opus: frame %zu -> %zu ms at target "
				     "%.1f kbps (last packet %zu bytes)\n",
				     frame_ms_, ms, target_bps_ / 1000.0,
				     ei.encoded_bytes);
				frame_ms_ = ms;
			}
		}

		return ei;
	}

private:
	/* Returns the target to pass to opus for the estimate's target bps */
	int hold_target(int bps)
	{
		uint64_t now = tmr_jiffies();

		last_bps_ = bps;
		if (!hold_ || target_bps_ <= 0 || bps <= target_bps_) {
			target_bps_ = bps;
			rise_ts_ = 0;
		}
		else if (!rise_ts_) {
			rise_ts_ = now;
			rise_min_bps_ = bps;
		}
		else {
			rise_min_bps_ = std::min(rise_min_bps_, bps);
			if (now - rise_ts_ >= TARGET_RISE_HOLD_MS)
				raise_target(now);
		}

		log_target(bps);

		return target_bps_;
	}

	/* Takes up the lowest target of the hold time, and holds again
	 * if the estimate is still above that */
	void raise_target(uint64_t now)
	{
		target_bps_ = rise_min_bps_;
		rise_ts_ = 0;
		if (last_bps_ > target_bps_) {
			rise_ts_ = now;
			rise_min_bps_ = last_bps_;
		}
	}

	/* Passes on a rise whose hold time is up without a new estimate */
	void release_held()
	{
		uint64_t now;

		if (!rise_ts_)
			return;
		now = tmr_jiffies();
		if (now - rise_ts_ < TARGET_RISE_HOLD_MS)
			return;

		raise_target(now);
		log_target(last_bps_);
		if (update_) {
			webrtc::BitrateAllocationUpdate update = *update_;

			update.target_bitrate =
				webrtc::DataRate::BitsPerSec(target_bps_);
			enc_->OnReceivedUplinkAllocation(update);
		}
		else {
			enc_->OnReceivedUplinkBandwidth(target_bps_,
							period_ms_);
		}
	}

	void log_target(int bps)
	{
		if (logged_bps_ >= 0
		    && std::abs(bps - logged_bps_) < 1000
		    && std::abs(target_bps_ - logged_held_bps_) < 1000)
			return;

		if (target_bps_ != bps) {
			info("pf: opus: target %.1f kbps, held at %.1f "
			     "(frame %zu ms)\n",
			     bps / 1000.0, target_bps_ / 1000.0, frame_ms_);
		}
		else {
			info("pf: opus: target %.1f kbps (frame %zu ms)\n",
			     bps / 1000.0, frame_ms_);
		}
		logged_bps_ = bps;
		logged_held_bps_ = target_bps_;
	}

	std::unique_ptr<webrtc::AudioEncoder> enc_;
	float floor_;
	bool hold_;
	int target_bps_ = 0;       /* passed to opus */
	uint64_t rise_ts_ = 0;     /* since when the target is above it */
	int rise_min_bps_ = 0;     /* lowest target since rise_ts_ */
	int last_bps_ = 0;         /* last target from the estimate */
	/* Last update from the estimate, to pass on a held rise */
	std::optional<webrtc::BitrateAllocationUpdate> update_;
	std::optional<int64_t> period_ms_;
	int logged_bps_ = -1;
	int logged_held_bps_ = -1;
	size_t frame_ms_ = 0;
	size_t overhead_ = 0;
};

/* The builtin encoders, with opus wrapped in LossFloorEncoder (read per
 * encoder, so it also works with the shared factory). The loss floor is
 * wcall_set_loss_params's FEC loss, 0 for none. When the opus fmtp says we
 * do the RED (SDP_OWN_RED_PT, see sdp_munge_audio), AdaptiveRedEncoder sits
 * between the two and takes the loss floor over: LossFloorEncoder's hold
 * then works on the whole audio target, RED included.
 */
class WireAudioEncoderFactory : public webrtc::AudioEncoderFactory {
public:
	WireAudioEncoderFactory()
		: base_(webrtc::CreateBuiltinAudioEncoderFactory())
	{
	}

	std::vector<webrtc::AudioCodecSpec> GetSupportedEncoders() override {
		return base_->GetSupportedEncoders();
	}

	std::optional<webrtc::AudioCodecInfo> QueryAudioEncoder(
		const webrtc::SdpAudioFormat& format) override {
		return base_->QueryAudioEncoder(format);
	}

	std::unique_ptr<webrtc::AudioEncoder> Create(
		const webrtc::Environment& env,
		const webrtc::SdpAudioFormat& format,
		Options options) override {
		std::unique_ptr<webrtc::AudioEncoder> enc;
		struct sdp_loss_params lp;
		float floor;
		bool hold;

		enc = base_->Create(env, format, options);
		if (!enc || !strcaseeq(format.name.c_str(), "opus"))
			return enc;

		sdp_get_loss_params(&lp);
		floor = (float)MAX(lp.fec_loss_pct, 0) / 100.0f;
		if (lp.fec_loss_pct > 0) {
			info("pf: opus encoder with FEC, loss floor %d%%\n",
			     lp.fec_loss_pct);
		}

		auto pt = format.parameters.find(SDP_OWN_RED_PT);
		if (pt != format.parameters.end()) {
			auto id = format.parameters.find(SDP_OWN_RED_ID);
			int red_pt = atoi(pt->second.c_str());
			std::shared_ptr<RedState> state;

			if (id != format.parameters.end())
				state = red_state_find((uint32_t)strtoul(
					id->second.c_str(), NULL, 10));
			info("pf: opus encoder with adaptive RED, pt %d, "
			     "%d copies\n", red_pt, red_pt > 0 ? lp.red : 0);
			enc = std::make_unique<AdaptiveRedEncoder>(
				std::move(enc), red_pt, lp.red, floor, state);
			floor = 0;
		}

		/* Without any audio or loss params opus doesn't adapt
		 * (see sdp_audio_plain), so there is nothing to hold */
		hold = !sdp_audio_plain();
		info("pf: opus target rise hold: %s\n",
		     hold ? "on" : "off (plain audio)");
		return std::make_unique<LossFloorEncoder>(std::move(enc),
			floor, hold);
	}

private:
	webrtc::scoped_refptr<webrtc::AudioEncoderFactory> base_;
};

class PeerConnectionThread : public webrtc::Thread {
public:
	virtual void Run() {
		debug("pf thread: %p running\n", pthread_self());

		ProcessMessages(webrtc::ThreadManager::kForever);
	}
};

static void md_destructor(void *arg)
{
	struct mq_data *md = (struct mq_data *)arg;

	switch(md->id) {
	case MQ_PC_GATHER:
	case MQ_PC_GATHER_DELAY:
		mem_deref(md->u.gather.sdp);
		mem_deref(md->u.gather.type);
		break;

	case MQ_DC_ESTAB:
	case MQ_DC_OPEN:
	case MQ_DC_CLOSE:
		mem_deref(md->u.dcestab.label);
		break;
		
	case MQ_DC_DATA:
		mem_deref(md->u.dcdata.mb);
		break;

	default:
		break;
	}

	list_unlink(&md->le);
}

static void push_mq(struct mq_data *md)
{
	lock_write_get(g_pf.mq.lock);
	list_append(&g_pf.mq.l, &md->le, md);
		
	mqueue_push(g_pf.mq.q, md->id, md);
	lock_rel(g_pf.mq.lock);
}

static void send_close(struct peerflow *pf, int err)
{
	struct mq_data *md;
	
	md = (struct mq_data *)mem_zalloc(sizeof(*md), md_destructor);
	if (!md) {
		warning("pf(%p): could not alloc md\n", pf);
		return;
	}
	md->id = MQ_PC_CLOSE;
	md->pf = pf;
	md->u.close.err = err;

	push_mq(md);
}

static void set_all_mute(bool muted)
{
	struct le *le;

	for(le = g_pf.pfl.head; le; le = le->next) {
		struct peerflow *pf = (struct peerflow *)le->data;

		if (pf && pf->audio.track) {
			pf->audio.track->set_enabled(!muted);
		}
	}
}


void nocand_handler(void *arg)
{
        struct peerflow *pf = (struct peerflow*)arg;

        info("pf(%p): calling gather handler after no candidates\n", pf);

	IFLOW_CALL_CB(pf->iflow, gatherh,
		      pf->iflow.arg);
}

void timer_restart(void *arg)
{
	struct peerflow *pf = (struct peerflow*)arg;
	info("pf(%p): calling restarth due to network drop\n", pf);

	pf->restart_deadline = 0;
	IFLOW_CALL_CB(pf->iflow, restarth,
		false, pf->iflow.arg);
}


static void handle_mq(struct peerflow *pf, struct mq_data *md, int id)
{
	if (NULL == pf) {
		switch(id) {
		case MQ_INTERNAL_SET_MUTE:
			info("%s SET_MUTE\n", __FUNCTION__);
			set_all_mute(g_pf.audio.muted);
			break;

		default:
			warning("%s pf is null\n", __FUNCTION__);
			break;
		}
	}
	else {
		switch(id) {
		case MQ_PC_ESTAB:
			IFLOW_CALL_CB(pf->iflow, estabh,
				      "dtls", "opus", pf->iflow.arg);
			IFLOW_CALL_CB(pf->iflow, rtp_stateh,
				      true, true, pf->iflow.arg);
			break;

		case MQ_PC_GATHER:
			IFLOW_CALL_CB(pf->iflow, gatherh,
				      pf->iflow.arg);
			break;

		case MQ_PC_GATHER_DELAY:
		        tmr_start(&pf->tmr_nocand, TMR_NOCAND_TIMEOUT, nocand_handler, pf);
			break;

		case MQ_PC_CLOSE:
			IFLOW_CALL_CB(pf->iflow, closeh,
				      EINTR, pf->iflow.arg);
			break;

		case MQ_PC_RESTART_NOW:
			tmr_start(&pf->tmr_restart, 1, timer_restart, pf);
			break;

		case MQ_PC_RESTART_DELAY:
		case MQ_PC_RESTART_HOLD: {
			const uint64_t now = tmr_jiffies();
			uint64_t ms;

			/* Failed: TMR_RESTART_INTERVAL from now. Out of
			 * failed again: only at the deadline.
			 */
			if (!pf->restart_deadline) {
				if (id == MQ_PC_RESTART_HOLD)
					break; /* no restart pending */
				pf->restart_deadline = now + TMR_RESTART_MAX;
			}
			ms = pf->restart_deadline > now ?
				pf->restart_deadline - now : 1;
			if (id == MQ_PC_RESTART_DELAY)
				ms = std::min(ms, (uint64_t)TMR_RESTART_INTERVAL);

			info("pf(%p): %s: restart in %llu ms\n", pf,
			     id == MQ_PC_RESTART_DELAY ? "failed"
			     : "out of failed, held", (unsigned long long)ms);
			tmr_start(&pf->tmr_restart, ms, timer_restart, pf);
			break;
		}

		case MQ_PC_RESTART_CANCEL:
			if (tmr_isrunning(&pf->tmr_restart))
				info("pf(%p): restart cancelled, "
				     "connection is back\n", pf);
			tmr_cancel(&pf->tmr_restart);
			pf->restart_deadline = 0;
			break;

		case MQ_DC_OPEN:
			info("%s DC_OPEN pf=%p arg=%p\n", __FUNCTION__, pf, pf->iflow.arg);
			IFLOW_CALL_CB(pf->iflow, dce_estabh,
				      pf->iflow.arg);
			break;

		case MQ_DC_ESTAB:
			info("%s DC_ESTAB pf=%p arg=%p\n", __FUNCTION__, pf, pf->iflow.arg);
			break;

		case MQ_DC_CLOSE:
			IFLOW_CALL_CB(pf->iflow, dce_closeh,
				      pf->iflow.arg);
			break;

		case MQ_DC_DATA:
			IFLOW_CALL_CB(pf->iflow, dce_recvh,
				      md->u.dcdata.mb->buf,
				      md->u.dcdata.mb->end,
				      pf->iflow.arg);
			break;

		default:
			break;
		}
	}

	md->handled = true;
}

static void run_mq_on_pf(struct peerflow *pf, bool call_func)
{
	struct le *le;
	
	lock_write_get(g_pf.mq.lock);
	le = g_pf.mq.l.head;
	while (le) {
		struct mq_data *md = (struct mq_data *)le->data;

		md = (struct mq_data *)mem_ref(md);
		le = le->next;
		if (pf == md->pf) {
			if (!call_func) {
				md->handled = true;
			}
			else {
				if (!md->handled) {
					lock_rel(g_pf.mq.lock);
					handle_mq(pf, md, md->id);
					lock_write_get(g_pf.mq.lock);					
				}
				mem_deref(md);
			}
		}
		mem_deref(md);
	}
	lock_rel(g_pf.mq.lock);
}

struct mq_entry {
	struct mq_data *md;

	struct le le;
};

static void mqe_destructor(void *arg)
{
	struct mq_entry *mqe = (struct mq_entry *)arg;

	list_unlink(&mqe->le);
	lock_write_get(g_pf.mq.lock);
	mem_deref(mqe->md);
	lock_rel(g_pf.mq.lock);
}

static void run_all_mq(void)
{
	struct list mql = LIST_INIT;
	struct le *le;
	
	lock_write_get(g_pf.mq.lock);
	le = g_pf.mq.l.head;
	while(le) {
		struct mq_data *md = (struct mq_data *)le->data;
		struct mq_entry *mqe;

		le = le->next;

		mqe = (struct mq_entry *)mem_zalloc(sizeof(*mqe), mqe_destructor);
		if (!mqe)
			continue;

		mqe->md = md;
		list_append(&mql, &mqe->le, mqe);

		list_unlink(&md->le);
	}
	lock_rel(g_pf.mq.lock);
		
	LIST_FOREACH(&mql, le) {
		struct mq_entry *mqe = (struct mq_entry *)le->data;
		struct mq_data *md = mqe->md;
		struct peerflow *pf = md->pf;

		switch(md->id) {
		case MQ_INTERNAL_SET_MUTE:
			break;

		default:
			lock_write_get(g_pf.lock);
			if (pf && valid_pf(pf)) {
				pf = (struct peerflow *)mem_ref(pf);
			}
			else if (pf) {
				debug("pf(%p): handle_all: spurious event: 0x%02x\n", pf, md->id);
				lock_rel(g_pf.lock);
				continue;
			}
			lock_rel(g_pf.lock);
			break;
		}
		
		if (!md->handled) {
			handle_mq(pf, md, md->id);
		}
		if (pf) {
			lock_write_get(g_pf.lock);
			mem_deref(pf);
			lock_rel(g_pf.lock);
		}
	}
	list_flush(&mql);
}

static void mq_handler(int id, void *data, void *arg)
{
	run_all_mq();
}


static enum avs_log_level severity2level(webrtc::LoggingSeverity severity)
{
	switch(severity) {
	case webrtc::LS_VERBOSE:
		return LOG_LEVEL_DEBUG;

	case webrtc::LS_INFO:
		return LOG_LEVEL_INFO;
		
	case webrtc::LS_WARNING:
		return LOG_LEVEL_WARN;
		
	case webrtc::LS_ERROR:
		return LOG_LEVEL_ERROR;
		
	default:
		return LOG_LEVEL_WARN;
	}
}

class LogSink : public webrtc::LogSink {
public:
	LogSink() {};
	virtual void OnLogMessage(const std::string& msg,
					   webrtc::LoggingSeverity severity,
					   const char* tag) {
		enum avs_log_level lvl = severity2level(severity);
#ifdef ANDROID
		__android_log_write(ANDROID_LOG_INFO, tag, msg.c_str());
#else
		avs_loglv(lvl, "[%s] %s", tag, msg.c_str());
#endif
	}

	virtual void OnLogMessage(const std::string& msg,
				   webrtc::LoggingSeverity severity) {
		
		enum avs_log_level lvl = severity2level(severity);
#ifdef ANDROID
		__android_log_write(ANDROID_LOG_INFO, "AVS", msg.c_str());
#else
		avs_loglv(lvl, "%s", msg.c_str());
#endif
	}
	
	
	virtual void OnLogMessage(const std::string& msg) {
#ifdef ANDROID
		__android_log_write(ANDROID_LOG_INFO, "AVS", msg.c_str());
#else
		error("%s", msg.c_str());
#endif
	}	
};

void peerflow_start_log(void)
{
	if (!g_pf.logsink) {
		g_pf.logsink = new LogSink();
		webrtc::LogMessage::AddLogToStream(g_pf.logsink, webrtc::LS_VERBOSE);
	}
}

static bool stats_log = true;

void peerflow_set_stats_log(bool enable)
{
	stats_log = enable;
	info("pf: stats log: %s\n", enable ? "on" : "off");
}

bool peerflow_get_stats_log(void)
{
	return stats_log;
}


static void peerflow_set_mute(bool muted)
{
	struct mq_data *md;
	
	info("pf: set_mute: %d muted=%d\n", muted, g_pf.audio.muted);
	
	if (g_pf.audio.muted == muted)
		return;
	
	g_pf.audio.muted = muted;

	if (!g_pf.initialized) {
		warning("pf: set_mute: not initialized\n");
		return;
	}

	md = (struct mq_data *)mem_zalloc(sizeof(*md), md_destructor);
	if (!md) {
		warning("pf: set_mute: failed to alloc md\n");
		return;
	}
	md->id = MQ_INTERNAL_SET_MUTE;
	push_mq(md);
}

static bool peerflow_get_mute(void)
{
	if (g_pf.initialized)
		return g_pf.audio.muted;
	else
		return false;
}

int peerflow_set_funcs(void)
{
	iflow_set_alloc(peerflow_alloc);

	iflow_register_statics(peerflow_destroy,
			       peerflow_set_mute,
			       peerflow_get_mute);

	return 0;
}

void peerflow_set_adm(void *adm)
{
	(void)adm;
}

/* Apply (no video) or lift the bandwidth estimate cap of the call; it bounds
 * what the bandwidth probing pads up to.
 */
static void pf_set_bwe_capped(struct peerflow *pf, bool capped)
{
	webrtc::BitrateSettings bs;
	webrtc::RTCError rerr;

	if (!pf->peerConn || pf->bwe_cap <= 0 || pf->bwe_capped == capped)
		return;

	if (capped) {
		bs.start_bitrate_bps = pf->bwe_cap;
		bs.max_bitrate_bps = pf->bwe_cap;
	}
	rerr = pf->peerConn->SetBitrate(bs);
	if (!rerr.ok()) {
		warning("pf(%p): SetBitrate failed: %s\n", pf, rerr.message());
		return;
	}
	pf->bwe_capped = capped;
	info("pf(%p): bandwidth cap %s (%d bps)\n",
	     pf, capped ? "applied" : "lifted", pf->bwe_cap);
}

/* While the selected pair is weak (no ping response for 5 s, or nothing
 * received for 2.5 s), WebRTC pings every 48 ms whatever the RTT: ~20 kbit/s
 * on the wire through TURN. On a link the audio already fills (gsm_14:
 * 14 kbit/s, pair RTT 5 s), a stall makes the responses late, the pair
 * weak, and the pings then keep the queue full (RTT 13-20 s, most pings
 * dropped), so the pair stays weak: 45 s without audio. On a slow link
 * (from an RTT of ICE_SLOW_RTT_ON_MS until below ICE_SLOW_RTT_OFF_MS)
 * ping a weak pair every ICE_SLOW_WEAK_PING_MS, as
 * often as a strong one: WebRTC rejects a weak interval longer than the
 * strong one (480 ms by default, IceConfig::IsValid). Elsewhere WebRTC's
 * fast pings stay, for call setup and network changes.
 * The RTT is the higher of the pair's and the audio's RTCP one: when the
 * link turns slow at once, the pair's RTT moves only with the first late
 * ping response, after the new RTT, while the pair goes weak after 5 s
 * without one; the RTCP reports show it within a few seconds (gsm_14:
 * 1.7 s RTCP 3 s after the switch, pair still 75 ms, weak 3 s later).
 * The bandwidth estimate falling to ICE_SLOW_BWE_ON_KBPS also makes the
 * link slow: it falls within 2 s of the switch, before the pair goes weak,
 * on both sides (the receiving side's RTCP RTT comes back through the same
 * queue, gsm_14: set 25 s after the switch). On a slow link it stays at
 * its ~10 kbit/s floor while the RTT swings between 0.3 and 6 s.
 * The receiving side's estimate is about the other direction and has no
 * update while ICE is down, so it armed only after reconnecting, after
 * its own weak pings (13 per second for 5 s, gsm_14). What it sees first
 * is its incoming audio played later and later (RecvDelay: by 0.7 s every
 * second from the switch, ICE disconnected 6 s after it): an excess delay
 * of ICE_SLOW_DELAY_ON_MS makes the link slow too (1.4 s after the
 * switch; none in calls without a slow link).
 * The link is slow until the RTT is below ICE_SLOW_RTT_OFF_MS, the
 * estimate is back to ICE_SLOW_BWE_OFF_KBPS (the audio alone keeps it at
 * 20-25 kbit/s on 40 kbit/s) and the excess delay below
 * ICE_SLOW_DELAY_OFF_MS.
 */
#define ICE_SLOW_RTT_ON_MS     2000
#define ICE_SLOW_RTT_OFF_MS    1000
#define ICE_SLOW_BWE_ON_KBPS     15
#define ICE_SLOW_BWE_OFF_KBPS    20
#define ICE_SLOW_DELAY_ON_MS   1000
#define ICE_SLOW_DELAY_OFF_MS   500
#define ICE_SLOW_WEAK_PING_MS   480

static void pf_update_ice_slow(struct peerflow *pf, int pair_rtt,
			       int rtcp_rtt, int bwe, int delay)
{
	webrtc::PeerConnectionInterface::RTCConfiguration config;
	webrtc::RTCError rerr;
	int rtt = MAX(pair_rtt, rtcp_rtt);
	bool slow;

	if (!pf->peerConn || pf->plain || (rtt < 0 && bwe < 0 && delay < 0))
		return;

	if (!pf->ice_slow && (rtt >= ICE_SLOW_RTT_ON_MS
			      || (bwe >= 0 && bwe <= ICE_SLOW_BWE_ON_KBPS)
			      || delay >= ICE_SLOW_DELAY_ON_MS))
		slow = true;
	else if (pf->ice_slow && rtt < ICE_SLOW_RTT_OFF_MS
		 && bwe >= ICE_SLOW_BWE_OFF_KBPS
		 && delay < ICE_SLOW_DELAY_OFF_MS)
		slow = false;
	else
		return;

	config = pf->peerConn->GetConfiguration();
	if (slow)
		config.ice_check_interval_weak_connectivity =
			ICE_SLOW_WEAK_PING_MS;
	else
		config.ice_check_interval_weak_connectivity = std::nullopt;

	/* Not retried on failure: the stats come every second */
	pf->ice_slow = slow;
	rerr = pf->peerConn->SetConfiguration(config);
	if (!rerr.ok()) {
		warning("pf(%p): SetConfiguration failed: %s\n",
			pf, rerr.message());
		return;
	}
	if (slow)
		info("pf(%p): slow link: RTT %d ms (pair %d, RTCP %d; from %d "
		     "ms), bwe %d kbps (from %d), recv delay +%d ms (from "
		     "%d), weak ICE checks every %d ms\n", pf, rtt, pair_rtt,
		     rtcp_rtt, ICE_SLOW_RTT_ON_MS, bwe, ICE_SLOW_BWE_ON_KBPS,
		     delay, ICE_SLOW_DELAY_ON_MS, ICE_SLOW_WEAK_PING_MS);
	else
		info("pf(%p): slow link over: RTT %d ms (pair %d, RTCP %d; "
		     "below %d ms), bwe %d kbps (from %d), recv delay +%d ms "
		     "(below %d), weak ICE checks as default\n", pf, rtt,
		     pair_rtt, rtcp_rtt, ICE_SLOW_RTT_OFF_MS, bwe,
		     ICE_SLOW_BWE_OFF_KBPS, delay, ICE_SLOW_DELAY_OFF_MS);
}

static void create_pc_deps(struct peerflow *pf,
			   webrtc::PeerConnectionFactoryDependencies &pc_deps)
{
	pc_deps.env = webrtc::CreateEnvironment(WireFieldTrials().CreateCopy());
	pc_deps.signaling_thread = g_pf.thread.get();
	pc_deps.network_thread = webrtc::Thread::Current();
	pc_deps.worker_thread = webrtc::Thread::Current();
	pc_deps.event_log_factory = std::make_unique<webrtc::RtcEventLogFactory>();

	/* Audio */
	pc_deps.audio_encoder_factory =
		webrtc::make_ref_counted<WireAudioEncoderFactory>();
	pc_deps.audio_decoder_factory =	webrtc::CreateBuiltinAudioDecoderFactory();

	/* Video */
	pc_deps.video_encoder_factory =
		std::make_unique<webrtc::VideoEncoderFactoryTemplate<webrtc::LibvpxVp8EncoderTemplateAdapter>>();
	pc_deps.video_decoder_factory =
		std::make_unique<webrtc::VideoDecoderFactoryTemplate<webrtc::LibvpxVp8DecoderTemplateAdapter>>();

#ifdef ANDROID
	pc_deps.adm = webrtc::CreateAndroidAudioDeviceModule(
				 *pc_deps.env,
				 webrtc::AudioDeviceModule::AudioLayer::kAndroidOpenSLESAudio);
#else
	if (pf && (pf->rec_path || pf->play_path)) {
		pc_deps.adm = new webrtc::record_audiodevice(pf->rec_path,
							     pf->play_path);
	}
	else if (pf && streq(pf->msys_name, "pstn")) {
		auto adm = webrtc::make_ref_counted<webrtc::pstn_audiodevice>(true);
		pc_deps.adm = adm;
		if (0 == pstn_adm_register(pf->convid, (void *)adm.get()))
			pf->pstn_adm = adm;
	}
	else {
		pc_deps.adm = (webrtc::AudioDeviceModule *)audio_io_create_adm();
	}
#endif

	/* Media must be explicilty enabled */
	webrtc::EnableMedia(pc_deps);
}

int peerflow_init(void)
{
	webrtc::PeerConnectionFactoryDependencies pc_deps;
	int err;

	if (g_pf.initialized)
		return EALREADY;

	info("pf_init\n");
	err = mqueue_alloc(&g_pf.mq.q, mq_handler, NULL);
	if (err)
		goto out;
	
	err = lock_alloc(&g_pf.mq.lock);
	if (err)
		goto out;
	
	list_init(&g_pf.mq.l);

	err = lock_alloc(&g_pf.lock);
	if (err)
		goto out;

	//rtc::LogMessage::LogToDebug(rtc::LS_INFO);

#ifndef ANDROID	/* webrtc logging crashes on Android due to JNI/JNA mix */
	//peerflow_start_log();
#endif

	//pf_platform_init();

	g_pf.thread = webrtc::Thread::Create();
	g_pf.thread->Start();
	g_pf.thread->BlockingCall([] {
		info("pf: init: starting runnable\n");
		pc_platform_init();
		info("pf: init: platform initialized\n");
	});

	// Regardless of whether we need them, we create a global PeerConnection factory.
	// This gives us the ability to use it for general calls or to create dedicated factories for
	// audio recording or PSTN forwarding.
	info("pf: init: create_pc_deps\n");
	create_pc_deps(NULL, pc_deps);
	info("pf: init: create mpf\n");
	g_pf.pc_factory = webrtc::CreateModularPeerConnectionFactory(std::move(pc_deps));

	if (!g_pf.pc_factory) {
		err = ENOSYS;
		goto out;
	}

	info("pf: init: capture source\n");
	g_pf.video.src = webrtc::make_ref_counted<wire::CaptureSource>();
	info("pf: init: done\n");
	g_pf.initialized = true;

 out:
	return err;
}

void peerflow_destroy(void)
{
	info("peerflow_destroy: initialized=%d\n", g_pf.initialized);

	/* CaptureSource doesn't reference count itself (no-op AddRef/Release),
	 * so dropping the scoped_refptr never frees it; delete it explicitly.
	 */
	delete g_pf.video.src.release();

	if (!g_pf.initialized)
		return;

	// This seems to hang forever
	//g_pf.thread->Stop();

	g_pf.pc_factory = nullptr;

	g_pf.mq.q = (struct mqueue *)mem_deref(g_pf.mq.q);
	list_flush(&g_pf.mq.l);
	g_pf.mq.lock = (struct lock *)mem_deref(g_pf.mq.lock);

	g_pf.lock = (struct lock *)mem_deref(g_pf.lock);

	g_pf.initialized = false;

	webrtc::LogMessage::RemoveLogToStream(g_pf.logsink);
	delete g_pf.logsink;
	g_pf.logsink = nullptr;
}


#if PC_STANDALONE
static void send_sdp(const char *sdp, const char *type,
		     struct peerflow *pf)
{
	struct mq_http_send *mqd;
		
	mqd = (struct mq_http_send *)mem_zalloc(sizeof(*mqd), NULL);
		
	struct econn_message *emsg;
	emsg = econn_message_alloc();
	econn_message_init(emsg, ECONN_SETUP, "sess");

	str_ncpy(emsg->src_userid, "aaaa-bbbb",
		 sizeof(emsg->src_userid));
	str_ncpy(emsg->src_clientid, "12345",
		 sizeof(emsg->src_clientid));
	str_dup(&emsg->u.setup.sdp_msg, sdp);
	econn_props_alloc(&emsg->u.setup.props, NULL);

	char *setup_msg;
	econn_message_encode(&setup_msg, emsg);
	mem_deref(emsg);

	mqd->data = (uint8_t *)setup_msg;
	mqd->len = str_len(setup_msg);				
	mqd->arg = (void *)pf;
	
	
	mqueue_push(g_pf.mq, MQ_HTTP_SEND, mqd);
}
#endif

class DataChanObserver : public webrtc::DataChannelObserver {
 public:
	DataChanObserver(struct peerflow *pf,
			 webrtc::scoped_refptr<webrtc::DataChannelInterface> dc)
	{
		pf_ = pf;
		dc_ = dc;
	}
	
	// The data channel sdtate have changed.
	virtual void OnStateChange() {

		webrtc::DataChannelInterface::DataState state;
		struct mq_data *md;

		state = dc_->state();

		md = (struct mq_data *)mem_zalloc(sizeof(*md), md_destructor);
		md->pf = pf_;
		md->u.dcestab.id = dc_->id();
		md->id = MQ_DC_OPEN;
		str_dup(&md->u.dcestab.label, dc_->label().c_str());
				
		switch (state) {
		case webrtc::DataChannelInterface::kOpen:			
			if (pf_->dc.ch == nullptr)
				pf_->dc.ch = dc_;

			md->id = MQ_DC_OPEN;
			break;

		case webrtc::DataChannelInterface::kClosed:
			md->id = MQ_DC_CLOSE;
			break;

		default:
			mem_deref(md);
			return;
		}

		push_mq(md);
		//mqueue_push(g_pf.mq, md->id, md);
	}
	
	//  A data buffer was successfully received.
	virtual void OnMessage(const webrtc::DataBuffer& buffer) {

		struct mq_data *md;

		md = (struct mq_data *)mem_zalloc(sizeof(*md), md_destructor);
		md->pf = pf_; //(struct peerflow *)mem_ref(pf_);
		md->u.dcdata.mb = mbuf_alloc(buffer.size());
		if (!md->u.dcdata.mb) {
			warning("pf(%p): dce data: no mbuf\n", pf_);
			mem_deref(md);
			return;
		}

		mbuf_write_mem(md->u.dcdata.mb,
			       (const uint8_t *)buffer.data.cdata(),
			       buffer.size());

		md->u.dcdata.id = dc_->id();
		
		md->id = MQ_DC_DATA;

		push_mq(md);
		//mqueue_push(g_pf.mq, md->id, md);
	}
	
	// The data channel's buffered_amount has changed.
	virtual void OnBufferedAmountChange(uint64_t previous_amount) {
		//printf("DC:bufferAmountChange:%llu\n", previous_amount);
	}

private:
	struct peerflow *pf_;
	webrtc::scoped_refptr<webrtc::DataChannelInterface> dc_;
	
};

class RtpObserver : public webrtc::RtpReceiverObserverInterface {
public:
	RtpObserver(webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rcvr,
		    struct peerflow *pf)
		:
		rcvr_(rcvr),
		pf_(pf)
	{
	}
	
	// Note: Currently if there are multiple RtpReceivers of the same media type,
	// they will all call OnFirstPacketReceived at once.
	//
	// In the future, it's likely that an RtpReceiver will only call
	// OnFirstPacketReceived when a packet is received specifically for its
	// SSRC/mid.
	virtual void OnFirstPacketReceived(webrtc::MediaType media_type)
	{
		std::vector<std::string> streams = rcvr_->stream_ids();
		info("pf(%p): OnFirstPacketReceived: mediatype=%s "
		     "sources: %zu streams=%zu\n",
		     pf_, webrtc::MediaTypeToString(media_type).c_str(),
		     rcvr_->GetSources().size(), streams.size());
	}

private:
	webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rcvr_;
	struct peerflow *pf_;
};


static void invoke_gather(struct peerflow *pf,
			  const webrtc::SessionDescriptionInterface *isdp)
{
	std::string sdp_str;
	struct mq_data *md;
	const char *type;

	tmr_cancel(&pf->tmr_gather);
	
	type = SdpTypeToString(isdp->GetType());
	
	md = (struct mq_data *)mem_zalloc(sizeof(*md), md_destructor);
	md->id = MQ_PC_GATHER;	
	md->pf = pf;
	str_dup(&md->u.gather.type, type);

	push_mq(md);
}

static void invoke_gather_delayed(struct peerflow *pf,
				  const webrtc::SessionDescriptionInterface *isdp)
{
	std::string sdp_str;
	struct mq_data *md;
	const char *type;

	tmr_cancel(&pf->tmr_gather);

	type = SdpTypeToString(isdp->GetType());

	md = (struct mq_data *)mem_zalloc(sizeof(*md), md_destructor);
	md->id = MQ_PC_GATHER_DELAY;
	md->pf = pf;
	str_dup(&md->u.gather.type, type);

	push_mq(md);
}


static void disconnect_timeout_handler(void *arg)
{
	struct peerflow *pf;

	pf = (struct peerflow *)arg;
	IFLOW_CALL_CB(pf->iflow, restarth,
		false, pf->iflow.arg);
}

static void gather_timeout_handler(void *arg)
{
	struct peerflow *pf = (struct peerflow *)arg;
	const webrtc::SessionDescriptionInterface *isdp;

	isdp = pf->peerConn->local_description();
	if (isdp)
		invoke_gather(pf, isdp);
}

class AvsPeerConnectionObserver : public webrtc::PeerConnectionObserver {
public:
	AvsPeerConnectionObserver(struct peerflow *pf) {
		pf_ = pf;
	}
	
	~AvsPeerConnectionObserver() {
	}

	// Triggered when the SignalingState changed.
	virtual void OnSignalingChange (
		webrtc::PeerConnectionInterface::SignalingState state) {
		
		info("pf(%p): signaling change: %s\n",
		     pf_, signal_state_name(state));

		switch(state) {
		case webrtc::PeerConnectionInterface::kHaveRemoteOffer:
			if (!pf_->gathered) {
				pf_->peerConn->CreateAnswer(pf_->sdpObserver,
							   *pf_->answerOptions);
			}
			break;

		default:
			break;
		}
	}

	// Triggered when media is received on a new stream from remote peer.
	virtual void OnAddStream (
		webrtc::scoped_refptr<webrtc::MediaStreamInterface> stream) {

		info("pf(%p): OnAddStream %s added\n",
		     pf_, stream->id().c_str());
	}

	// Triggered when a remote peer closes a stream.
	virtual void OnRemoveStream (
		webrtc::scoped_refptr<webrtc::MediaStreamInterface> stream) {

		info("pf(%p): stream %s added\n",
		     pf_, stream->id().c_str());
	}

	// Triggered when a remote peer opens a data channel.
	virtual void OnDataChannel (
		webrtc::scoped_refptr<webrtc::DataChannelInterface> dc) {

		struct mq_data *md;

		info("pf(%p): data channel %d opened\n", pf_, dc->id());

		webrtc::DataChannelObserver *observer;
		
		observer = new DataChanObserver(pf_, dc);
		dc->RegisterObserver(observer);

		md = (struct mq_data *)mem_zalloc(sizeof(*md), md_destructor);
		if (!md) {
			warning("pf(%p): failed to alloc md\n", pf_);
			return;
		}

		md->pf = pf_;
		md->u.dcestab.id = dc->id();
		str_dup(&md->u.dcestab.label, dc->label().c_str());

		md->id = MQ_DC_ESTAB;

		push_mq(md);
		//mqueue_push(g_pf.mq, md->id, md);
	}

	// Triggered when renegotiation is needed. For example, an ICE restart
	// has begun.
	virtual void OnRenegotiationNeeded() {
		info("pf(%p): renegotiation needed\n", pf_);
	}


	void SendMQMessage(int msgid) {
		struct mq_data *md;
		md = (struct mq_data *)mem_zalloc(sizeof(*md),
						  md_destructor);
		if (!md) {
			warning("pf(%p): could not alloc md\n", pf_);
			return;
		}
		md->pf = pf_;
		md->id = msgid;

		push_mq(md);
	}

	// Called any time the IceConnectionState changes.
	//
	// Note that our ICE states lag behind the standard slightly. The most
	// notable differences include the fact that "failed" occurs after 15
	// seconds, not 30, and this actually represents a
	// combination ICE + DTLS state, so it may be "failed" if DTLS
	// fails while ICE succeeds.
	virtual void OnIceConnectionChange (
	       webrtc::PeerConnectionInterface::IceConnectionState state) {
		struct mq_data *md;

		info("pf(%p): ice connection state: %s\n",
		     pf_, ice_connection_state_name(state));
	}

	// Called any time the PeerConnectionState changes.
	virtual void OnConnectionChange (
	      webrtc::PeerConnectionInterface::PeerConnectionState state) {
		
		info("pf(%p): connection change: %s\n",
		     pf_, connection_state_name(state));

		if (!pf_)
			return;

		switch (state) {
		case webrtc::PeerConnectionInterface::PeerConnectionState::kConnected:
			if (!pf_->plain)
				SendMQMessage(MQ_PC_RESTART_CANCEL);
			SendMQMessage(MQ_PC_ESTAB);
			break;

		/* Not terminal in libwebrtc, unlike the standard: failed
		 * means no candidate pair got a ping response for 15 s
		 * (ice_inactive_timeout), but the pairs live on until 30 s
		 * without receiving anything, and any packet or response
		 * makes them work again (P2PTransportChannel::
		 * ComputeIceTransportState, Connection::dead). On a
		 * congested link the responses are only late, so wait.
		 * Plain audio restarts at once, as release-10.5 did.
		 */
		case webrtc::PeerConnectionInterface::PeerConnectionState::kFailed:
			if (pf_->plain) {
				warning("pf(%p): connection failed, "
					"restarting...\n", pf_);
				SendMQMessage(MQ_PC_RESTART_NOW);
				break;
			}
		        warning("pf(%p): connection failed, restarting unless "
				"it comes back\n", pf_);
			SendMQMessage(MQ_PC_RESTART_DELAY);
			break;

		/* After failed: a pair works again, so the link is alive */
		case webrtc::PeerConnectionInterface::PeerConnectionState::kDisconnected:
		case webrtc::PeerConnectionInterface::PeerConnectionState::kConnecting:
			if (!pf_->plain)
				SendMQMessage(MQ_PC_RESTART_HOLD);
			break;

		case webrtc::PeerConnectionInterface::PeerConnectionState::kClosed:
		{
			webrtc::scoped_refptr<wire::CallStatsCallback> cb =
				webrtc::make_ref_counted<wire::CallStatsCallback>(pf_);

			pf_->peerConn->GetStats(cb.get());
				
			send_close(pf_, 0);
		}
		break;

		default:
			break;

		}
	}

	// Called any time the IceGatheringState changes.
	virtual void OnIceGatheringChange (
		webrtc::PeerConnectionInterface::IceGatheringState state) {

		const webrtc::SessionDescriptionInterface *isdp;
				
		info("pf(%p): IceGathering: %s gathered=%s ncands=%d\n",
		     pf_, gathering_state_name(state),
		     pf_->gathered ? "yes" : "no",
		     pf_->ncands);
		
		switch(state) {
		case webrtc::PeerConnectionInterface::kIceGatheringGathering:
			break;

		case webrtc::PeerConnectionInterface::kIceGatheringComplete:
			if (pf_->gathered)
				return;

			isdp = pf_->peerConn->local_description();
			if (!isdp) {
				warning("pf(%p): ice gathering no local SDP\n", pf_);
				return;
			}

			// Check that we have at least 1 candidate
			if (pf_->ncands < 1) {
				info("pc(%p): ice gathering no candidates\n", pf_);
				invoke_gather_delayed(pf_, isdp);

				/*
				if (isdp->GetType() == webrtc::SdpType::kOffer) {
					pf_->peerConn->CreateOffer(pf_->sdpObserver, *pf_->offerOptions);
				}
				else {
					pf_->peerConn->CreateAnswer(pf_->sdpObserver, *pf_->answerOptions);
				}
				*/
				return;
			}
			pf_->gathered = true;
			invoke_gather(pf_, isdp);
			break;

		default:
			break;
		}

	out:
		return;
	}

	// A new ICE candidate has been gathered.
	virtual void OnIceCandidate(const webrtc::IceCandidateInterface* icand)
	{
		std::string cand_str;

		if (!icand) {
			const webrtc::SessionDescriptionInterface *isdp;

			info("pf(%p): OnIceCandidate: end-of-candidates\n", pf_);
			pf_->gathered = true;
			isdp = pf_->peerConn->local_description();
			if (isdp)
				invoke_gather(pf_, isdp);
			else {
				warning("pf(%p): ice candidate no local SDP\n", pf_);
			}
			return;
		}
		
		const webrtc::Candidate& cand = icand->candidate();
		
		icand->ToString(&cand_str);
		info("pf(%p): OnIceCandidate: %s url=%s has %d candidates\n",
		     pf_, cand_str.c_str(), icand->server_url().c_str(), pf_->ncands);

		++pf_->ncands;

		if (cand.type() == webrtc::IceCandidateType::kRelay) {
			
			info("pf(%p): received RELAY candidate\n", pf_);

			if (!tmr_isrunning(&pf_->tmr_gather)) {
				tmr_start(&pf_->tmr_gather, TMR_GATHER_TIMEOUT,
					  gather_timeout_handler, pf_);
			}
		}
#if 0
		if (!pf_->gathered && cand.type() == webrtc::IceCandidateType::kRelay) {
			info("pf(%p): first RELAY candidate\n", pf_);
			pf_->gathered = true;

			const webrtc::SessionDescriptionInterface *isdp;

			isdp = pf_->peerConn->local_description();
			if (isdp)
				invoke_gather(pf_, isdp);
			else {
				warning("pf(%p): ice candidate no local SDP\n", pf_);
				return;
			}
		}
#endif
	}

	// Ice candidates have been removed.
	virtual void OnIceCandidatesRemoved(
		const std::vector<webrtc::Candidate>& candidates) {
	}

	// Called when the ICE connection receiving status changes.
	virtual void OnIceConnectionReceivingChange(bool receiving) {
	}

	// Called when the selected candidate pair changes. A switch to
	// another network (network id) resets the bandwidth estimate.
	virtual void OnIceSelectedCandidatePairChanged(
		const webrtc::CandidatePairChangeEvent& event) {
		const webrtc::Candidate& lc =
			event.selected_candidate_pair.local_candidate();
		const webrtc::Candidate& rc =
			event.selected_candidate_pair.remote_candidate();

		info("pf(%p): selected pair: reason=\"%s\" "
		     "local=%s %s %s%s%s net=%s/%u/%s cost=%u "
		     "remote=%s %s %s net=%u cost=%u "
		     "disconnected=%lld ms\n",
		     pf_, event.reason.c_str(),
		     std::string(lc.type_name()).c_str(),
		     lc.protocol().c_str(),
		     lc.address().ToString().c_str(),
		     lc.relay_protocol().empty() ? "" : " relay=",
		     lc.relay_protocol().c_str(),
		     lc.network_name().c_str(), lc.network_id(),
		     webrtc::AdapterTypeToString(lc.network_type()).c_str(),
		     lc.network_cost(),
		     std::string(rc.type_name()).c_str(),
		     rc.protocol().c_str(),
		     rc.address().ToString().c_str(),
		     rc.network_id(), rc.network_cost(),
		     (long long)event.estimated_disconnected_time_ms);
	}

	// This is called when a receiver and its track are created.
	// Note: This is called with both Plan B and Unified Plan semantics.
	// Unified Plan users should prefer OnTrack,
	// OnAddTrack is only called as backwards
	// compatibility
	// (and is called in the exact same situations as OnTrack).
	virtual void OnAddTrack(
		webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rx,
		const std::vector<webrtc::scoped_refptr<webrtc::MediaStreamInterface>>& streams) {
		webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track =
			rx->track();
		char *label = NULL;
		char *kind = NULL;
		const char *userid = NULL;
		const char *clientid = NULL;
		const char *dec_uid = NULL;
		int err = 0;

		if (track == nullptr)
			return;

		str_dup(&label, track->id().c_str());
		str_dup(&kind, track->kind().c_str());
			
		info("pf(%p): OnAddTrack %s track added id=%s\n", pf_, kind, label);

		track->set_enabled(true);

		if (streq(kind, webrtc::MediaStreamTrackInterface::kAudioKind)) {
			struct sdp_loss_params lp;

			sdp_get_loss_params(&lp);
			if (lp.jb_min_ms > 0) {
				info("pf(%p): audio jitter buffer minimum %d ms\n",
				     pf_, lp.jb_min_ms);
				rx->SetJitterBufferMinimumDelay(
					lp.jb_min_ms / 1000.0);
			}
		}

		struct conf_member *cm;

		lock_write_get(pf_->cml.lock);
		cm = conf_member_find_by_label(&pf_->cml.list, label);
		if (cm) {
			userid = cm->userid;
			clientid = cm->clientid;
			dec_uid = cm->userid_hash;
		}
		else if (pf_->conv_type == ICALL_CONV_TYPE_CONFERENCE) {
			userid = "";
			clientid = "";
		}
		else if (pf_->conv_type != ICALL_CONV_TYPE_CONFERENCE &&
			 pf_->userid_remote && pf_->clientid_remote) {
			userid = pf_->userid_remote;
			clientid = pf_->clientid_remote;
		}
		else {
			warning("pf(%p); no conf member for label: %s\n", pf_, label);
			lock_rel(pf_->cml.lock);
			goto out;
		}
		lock_rel(pf_->cml.lock);

		if (streq(kind, webrtc::MediaStreamTrackInterface::kVideoKind))
		{
			webrtc::VideoSinkWants vsw;
			webrtc::VideoTrackInterface *vtrack =
				(webrtc::VideoTrackInterface *)track.get();
			struct render_le *render;
			wire::VideoRendererSink *sink = new wire::VideoRendererSink(pf_,
				userid, clientid);

			render = (struct render_le *)mem_zalloc(sizeof(*render),
				render_destructor);
			render->sink = sink;
			render->track = vtrack;
			list_append(&pf_->video.renderl, &render->le, render);
			vtrack->AddOrUpdateSink(sink, vsw);

#if DOUBLE_ENCRYPTION
			if (pf_->conv_type == ICALL_CONV_TYPE_CONFERENCE) {
				webrtc::scoped_refptr<wire::FrameDecryptor> decryptor(
					webrtc::make_ref_counted<wire::FrameDecryptor>(
					FRAME_MEDIA_VIDEO, pf_));
				int e2 = decryptor->SetKeystore(pf_->keystore);
				if (e2) {
					warning("pf(%p): failed to set keystore for "
						"decryptor (%m)\n",
						pf_, err);
				}
				if (dec_uid) {
					err = decryptor->SetUserID(dec_uid);
					if (err) {
						warning("pf(%p): failed to set userid for "
							"decryptor (%m)\n",
							pf_, err);
					}
				}
				rx->SetFrameDecryptor(decryptor);
			}
#endif
		}
		else if (streq(kind, webrtc::MediaStreamTrackInterface::kAudioKind))
		{
#if DOUBLE_ENCRYPTION
			if (pf_->conv_type == ICALL_CONV_TYPE_CONFERENCE) {
				webrtc::scoped_refptr<wire::FrameDecryptor> decryptor(
					webrtc::make_ref_counted<wire::FrameDecryptor>(
					FRAME_MEDIA_AUDIO, pf_));
				int e2 = decryptor->SetKeystore(pf_->keystore);
				if (e2) {
					warning("pf(%p): failed to set keystore for "
						"decryptor (%m)\n",
						pf_, e2);
				}
				if (dec_uid) {
					err = decryptor->SetUserID(dec_uid);
					if (err) {
						warning("pf(%p): failed to set userid for "
							"decryptor (%m)\n",
							pf_, e2);
					}
				}
				rx->SetFrameDecryptor(decryptor);
			}
			else
#endif
			if (pf_->conv_type == ICALL_CONV_TYPE_ONEONONE) {
				rx->SetFrameDecryptor(pf_->cbr_det_remote);
			}
		}

out:
		mem_deref(label);
		mem_deref(kind);
	}

	// This is called when signaling indicates a transceiver will
	// be receiving media from the remote endpoint.
	// This is fired during a call to
	// SetRemoteDescription. The receiving track can be accessed by:
	// |transceiver->receiver()->track()| and its associated streams by
	// |transceiver->receiver()->streams()|.
	// Note: This will only be called if Unified Plan semantics
	// are specified.
	// This behavior is specified in section 2.2.8.2.5 of the "Set the
	// RTCSessionDescription" algorithm:
	// https://w3c.github.io/webrtc-pf/#set-description
	virtual void OnTrack(
		webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> txrx) {

		info("pf(%p): OnTrack: track added: id=%s\n",
		     pf_, txrx->receiver()->id().c_str());

		//rtc::VideoSinkWants vsw;
		//receiver->track()->AddOrUpdateSink(new VideoRendererSink(), vsw);
		
	}

	// Called when signaling indicates that media will no longer
	// be received on a track.
	// With Plan B semantics, the given receiver will have been
	// removed from the PeerConnection and the track muted.
	// With Unified Plan semantics, the receiver will remain but the
	// transceiver will have changed direction to either sendonly or
	//inactive.
	// https://w3c.github.io/webrtc-pf/#process-remote-track-removal
	virtual void OnRemoveTrack(
		webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rx) {

		webrtc::scoped_refptr<webrtc::MediaStreamTrackInterface> track =
			rx->track();

		struct le *le;

		LIST_FOREACH(&pf_->video.renderl, le) {
			struct render_le *render;
			render = (struct render_le *)le->data;
			
			if (render->track == track) {
				list_unlink(&render->le);
				break;
			}
		}
	}

	// Called when an interesting usage is detected by WebRTC.
	// An appropriate action is to add information about the context of the
	// PeerConnection and write the event to some kind of
	// "interesting events" log function.
	// The heuristics for defining what constitutes "interesting" are
	// implementation-defined.
	virtual void OnInterestingUsage(int usage_pattern) {
	}

private:
	struct peerflow *pf_;
};

class OfferObserver : public webrtc::SetLocalDescriptionObserverInterface {
public:
	OfferObserver(struct peerflow *pf)
		:
		pf_(pf) {
	};

	virtual ~OfferObserver()
	{
	};

	void AddRef() const
	{
	}

	virtual webrtc::RefCountReleaseStatus Release() const
	{
		return webrtc::RefCountReleaseStatus::kDroppedLastRef;
	}

	virtual void OnSuccess()
	{
		info("pf(%p): setSdpOffer successfull\n", pf_);
	}

	virtual void OnFailure(webrtc::RTCError err)
	{
		warning("pf(%p): setSdpOffer failed: %s\n",
			pf_, err.message());

		send_close(pf_, EINTR);
	}
	
	virtual void OnSetLocalDescriptionComplete(webrtc::RTCError err)
	{
		if (err.ok())
			this->OnSuccess();
		else
			this->OnFailure(err);
	}

private:
	struct peerflow *pf_;
};


class AnswerObserver : public webrtc::SetLocalDescriptionObserverInterface {
public:
	AnswerObserver(struct peerflow *pf)
		:
		pf_(pf)
	{
	};

	virtual ~AnswerObserver()
	{
	};

	void AddRef() const
	{
	}

	virtual webrtc::RefCountReleaseStatus Release() const
	{
		return webrtc::RefCountReleaseStatus::kDroppedLastRef;
	}

	virtual void OnSuccess()
	{
		bool success;

		info("pf(%p): setSdpAnswer sucessfull\n", pf_);
	}

	virtual void OnFailure(webrtc::RTCError err)
	{
		warning("pf(%p): setSdpAnswer failed: %s\n",
			pf_, err.message());

		send_close(pf_, EINTR);
	}

	virtual void OnSetLocalDescriptionComplete(webrtc::RTCError err)
	{
		if (err.ok())
			this->OnSuccess();
		else
			this->OnFailure(err);
	}

private:
	struct peerflow *pf_;
};

class SdpRemoteObserver
	:
	public webrtc::SetRemoteDescriptionObserverInterface {
public:
	SdpRemoteObserver(struct peerflow *pf)
		:
		pf_(pf)
	{
	};
	~SdpRemoteObserver()
	{
	};

	void AddRef() const
	{
	}

	virtual webrtc::RefCountReleaseStatus Release() const
	{
		return webrtc::RefCountReleaseStatus::kDroppedLastRef;
	}
	
	virtual void OnSetRemoteDescriptionComplete(webrtc::RTCError err)
	{
		info("OnSetRemoteDescriptionComplete(%p): %s\n", pf_, err.ok() ? "OK" : "FAIL");

		if (!err.ok())
			return;

		const webrtc::SessionDescriptionInterface *rsdp = pf_->peerConn->remote_description();
		info("peerflow(%p): remote sdp=%p\n", pf_, rsdp);
		if (rsdp)
			rsdp->ToString(&pf_->remoteSdp);

		if (pf_->conv_type != ICALL_CONV_TYPE_CONFERENCE)
			return;

		auto trxs = pf_->peerConn->GetTransceivers();
		bool is_old_api = std::any_of(trxs.begin(), trxs.end(),[](const auto& t) { return t->mid() == "video"; });

		info("pf(%p): %d trxs, oldApi: %d\n", pf_, (int)trxs.size(), is_old_api);

		for(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> txrx: trxs) {
			std::string mid = txrx->mid().value_or("-");

			webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender = txrx->sender();
			webrtc::RtpParameters params = sender->GetParameters();

			if (txrx->media_type() != webrtc::MediaType::VIDEO
			    || (mid != "video" && (mid != "1" && !is_old_api)))
				continue;

			if (pf_->call_type == ICALL_CALL_TYPE_VIDEO ||
			    pf_->vstate != ICALL_VIDEO_STATE_STOPPED) {

				txrx->SetDirection(webrtc::RtpTransceiverDirection::kSendRecv);

				webrtc::scoped_refptr<webrtc::RtpSenderInterface> sender = txrx->sender();
				sender->SetTrack(pf_->video.track.get());
#if DOUBLE_ENCRYPTION
				if (pf_->video.ssrc)
					pf_->video.encryptor->SetSsrc(pf_->video.ssrc);
				sender->SetFrameEncryptor(pf_->video.encryptor);
#endif
				webrtc::RtpParameters params = sender->GetParameters();

#if 0
				for(int i = 0; i < params.encodings.size(); ++i) {
					webrtc::RtpEncodingParameters *enc = &params.encodings[i];

					enc->max_framerate = 15;
					enc->scalability_mode = SCALABILITY_MODE;
					if (enc->rid == RID_LO) {
						enc->max_bitrate_bps = VIDEO_BITRATE_LO;
						enc->scale_resolution_down_by = 2;
						enc->active = true;
					}
					else if (enc->rid == RID_HI) {
						enc->max_bitrate_bps = VIDEO_BITRATE_HI;
						enc->scale_resolution_down_by = 1;
						enc->active = true;
					}
				}
#endif

				params.degradation_preference = webrtc::DegradationPreference::MAINTAIN_RESOLUTION;
				sender->SetParameters(params);
				sender->track()->set_enabled(true);

				break;
			}
		}
	}

private:
	struct peerflow *pf_;
};


std::unique_ptr<webrtc::SessionDescriptionInterface>
sdp_interface(const char *sdp,
	      webrtc::SdpType type)
{
	webrtc::SdpParseError parse_err;
	std::unique_ptr<webrtc::SessionDescriptionInterface> isdp;

	if (!sdp)
		return nullptr;

	switch (type) {
	case webrtc::SdpType::kOffer:
		isdp = webrtc::CreateSessionDescription(webrtc::SdpType::kOffer, sdp, &parse_err);
		break;
		
	case webrtc::SdpType::kAnswer:
		isdp = webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer, sdp, &parse_err);
		break;

	default:
		break;
	}

	if (!isdp) {
		warning("peerflow: failed to parse SDP: "
			"line=%s reason=%s\n",
			parse_err.line.c_str(),
			parse_err.description.c_str());
	}

	return isdp;
}


class SdpObserver : public webrtc::CreateSessionDescriptionObserver {
public:
	SdpObserver(struct peerflow *pf)
		:
		pf_(pf) {
	};

	~SdpObserver() {
	};

	void AddRef() const {
	}

	virtual webrtc::RefCountReleaseStatus Release() const
	{
		return webrtc::RefCountReleaseStatus::kDroppedLastRef;
	}
	virtual void OnSuccess(webrtc::SessionDescriptionInterface *isdp)
	{
		webrtc::SdpType type;
		struct sdp_session *sess = NULL;
		std::string sdp_str;
		const char *sdp = NULL;
		std::unique_ptr<webrtc::SessionDescriptionInterface> imod_sdp;
		int err;

		type = isdp->GetType();
		info("pf(%p): SDP-%s created successfully on pc=%p\n",
		     pf_, SdpTypeToString(type), pf_->peerConn.get());

		if (!isdp->ToString(&sdp_str)) {
			warning("pf(%p): ToString failed\n", pf_);
			return;
		}
		
		
		switch(type) {
		case webrtc::SdpType::kOffer:
			info("SDP-offer-fromPC: %s\n", sdp_str.c_str());

			err = sdp_dup(&sess, pf_->conv_type,
				      sdp_str.c_str(), true);
			if (err) {
				warning("pf(%p): sdp_dup failed: %m\n", pf_, err);
				return;
			}

			sdp_check(sdp_str.c_str(), true, true, NULL, pf_norelay_handler, NULL, pf_);
			sdp = sdp_modify_offer(sess,
					       pf_->conv_type,
					       pf_->vstate == ICALL_VIDEO_STATE_SCREENSHARE,
					       pf_->audio.local_cbr);

			info("SDP-offer-moded: %s\n", sdp);

			imod_sdp = sdp_interface(sdp, webrtc::SdpType::kOffer);
			pf_->peerConn->SetLocalDescription(std::move(imod_sdp),
							   pf_->offerObserver);
			break;

		case webrtc::SdpType::kAnswer: {
			info("SDP-answer-fromPC: %s\n", sdp_str.c_str());

			err = sdp_dup(&sess, pf_->conv_type,
				      sdp_str.c_str(), false);
			if (err) {
				warning("pf(%p): sdp_dup failed: %m\n",pf_ , err);
				return;
			}
			
			sdp_check(sdp_str.c_str(), true, false, NULL, pf_norelay_handler, NULL, pf_);

			sdp = sdp_modify_answer(sess,
						pf_->conv_type,
						pf_->vstate == ICALL_VIDEO_STATE_SCREENSHARE,
						pf_->audio.local_cbr);
			info("SDP-answer-moded: %s\n", sdp);

			imod_sdp = sdp_interface(sdp, webrtc::SdpType::kAnswer);
			pf_->peerConn->SetLocalDescription(std::move(imod_sdp),
							   pf_->answerObserver);
		}
			break;

		default:
			break;
		}

		mem_deref((void *)sess);
		mem_deref((void *)sdp);
	}

	virtual void OnFailure(webrtc::RTCError err) {
		warning("pf(%p); SDP-Failure: %s\n", pf_, err.message());
	}

private:
	struct peerflow *pf_;
};


class AddDecoderObserver
       :
       public webrtc::SetRemoteDescriptionObserverInterface {
public:
       AddDecoderObserver(struct peerflow *pf)
               :
               pf_(pf) {
       };
       ~AddDecoderObserver() {
       };

       void AddRef() const {
       }

       virtual webrtc::RefCountReleaseStatus Release() const {
               return webrtc::RefCountReleaseStatus::kDroppedLastRef;
       }
       
       virtual void OnSetRemoteDescriptionComplete(webrtc::RTCError err) {

               info("AddDecoderObserver::OnSetRemote: remote SDP complete: %s\n", err.message());
               if (err.ok()) {
                       pf_->peerConn->CreateAnswer(pf_->addDecoderSdpObserver, *pf_->answerOptions);
               }
       }

private:
       struct peerflow *pf_;
};

class AddDecoderSdpObserver : public webrtc::CreateSessionDescriptionObserver {
public:
	AddDecoderSdpObserver(struct peerflow *pf)
		:
		pf_(pf) {
	};

	~AddDecoderSdpObserver() {
	};

	void AddRef() const {
	}

	virtual webrtc::RefCountReleaseStatus Release() const {
		return webrtc::RefCountReleaseStatus::kDroppedLastRef;
	}
	virtual void OnSuccess(webrtc::SessionDescriptionInterface *isdp)
	{
		webrtc::SdpType type;

		type = isdp->GetType();
		info("pf(%p): addDecoder SDP-%s\n",
		     pf_, SdpTypeToString(type));

		pf_->peerConn->SetLocalDescription(pf_->decoderAnswerObserver);
	}

	virtual void OnFailure(webrtc::RTCError err) {
		error("pf(%p): SDP-Failure: %s\n", err.message());
	}

private:
	struct peerflow *pf_;
};


static void timer_cbr(void *arg)
{
	struct peerflow *pf = (struct peerflow *)arg;
	bool cbr_detected;

	if (pf && pf->cbr_det_local && pf->cbr_det_remote) {
		cbr_detected = pf->cbr_det_local->Detected()
			&& pf->cbr_det_remote->Detected();

		IFLOW_CALL_CB(pf->iflow, acbr_detecth,
			cbr_detected ? 1 : 0, pf->iflow.arg);
	}
	tmr_start(&pf->tmr_cbr, TMR_CBR_INTERVAL, timer_cbr, pf);
}


static int create_pf(struct peerflow *pf)
{
	webrtc::AudioOptions auopts;
	webrtc::VideoSinkWants vsw;
	bool recv_video;
	int err = 0;

	recv_video = pf->call_type != ICALL_CALL_TYPE_FORCED_AUDIO;

	pf->offerOptions =
		new webrtc::PeerConnectionInterface::RTCOfferAnswerOptions(
				recv_video, 1, false, true, true);
	pf->answerOptions =
		new webrtc::PeerConnectionInterface::RTCOfferAnswerOptions(
				recv_video, 1, false, true, true);
	
	pf->config->tcp_candidate_policy =
		webrtc::PeerConnectionInterface::kTcpCandidatePolicyDisabled;
	pf->config->bundle_policy =
		webrtc::PeerConnectionInterface::kBundlePolicyMaxBundle;
	pf->config->sdp_semantics =
		webrtc::SdpSemantics::kUnifiedPlan;

	// Option to disable link-local networks for quicker gathering
	//pf->config->disable_link_local_networks = true;

	// If on wifi, skip gathering on cellular data interfaces
	//pf->config->candidate_network_policy =
	//        webrtc::PeerConnectionInterface::kCandidateNetworkPolicyLowCost;

#if DOUBLE_ENCRYPTION
	if (pf->conv_type == ICALL_CONV_TYPE_CONFERENCE) {
		webrtc::CryptoOptions crypto;

		crypto.srtp.enable_gcm_crypto_suites = true; 
		crypto.sframe.require_frame_encryption = true;
		pf->config->crypto_options = crypto;
	}
#endif

	bool privacy = msystem_get_privacy(msystem_instance());
	if (privacy)
		pf->config->type = webrtc::PeerConnectionInterface::kRelay; 
	else 
		pf->config->type = webrtc::PeerConnectionInterface::kAll; 

	// Keep only the first TURN port that gets ready on each network.
	// The others never pair, so they have no permissions to refresh
	// (all at once, 4 minutes into the call) and their relay
	// candidates are not offered (see turn_use in ecall.c). This
	// applies also without any audio or loss params (plain).
	pf->config->turn_port_prune_policy = webrtc::KEEP_FIRST_READY;

	std::unique_ptr<webrtc::PortAllocator> port_allocator = nullptr;
	
	struct msystem_proxy *proxy = msystem_get_proxy();

	if (proxy) {
		/* This approach is deprecated and using a
		 * PacketSocketFactory is the correct approach now
		 */
#if 0
		webrtc::ProxyInfo pri;
		webrtc::SocketAddress sa(proxy->host, proxy->port);
		webrtc::PhysicalSocketServer socket_server;


		pri.type = webrtc::PROXY_HTTPS;
		pri.address = sa;

		port_allocator = absl::make_unique<webrtc::BasicPortAllocator>(
					   new webrtc::BasicNetworkManager(&socket_server),
					   nullptr);
		
		port_allocator->set_proxy("wire-call", pri);
#endif
	}

	webrtc::PeerConnectionDependencies deps(pf->observer);
	deps.allocator = std::move(port_allocator);
	webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::PeerConnectionInterface>> pcorerr;
	webrtc::PeerConnectionFactoryDependencies pc_deps;
	webrtc::scoped_refptr<webrtc::PeerConnectionFactoryInterface> factory;

	if (pf->rec_path || pf->play_path || streq(pf->msys_name, "pstn")) {
		// we will create a new PeerConnectionFactory for each call in case of audio recording, playback or PSTN forwarding
		create_pc_deps(pf, pc_deps);
		factory = webrtc::CreateModularPeerConnectionFactory(std::move(pc_deps));
	} else {
		// reuse the global PeerConnectionFactory for regular calls to avoid system conflicts
		factory = g_pf.pc_factory;
	}

	if (!factory) {
		err = ENOSYS;
		return err;
	}

	pcorerr = factory->CreatePeerConnectionOrError(*pf->config,
						       std::move(deps));
	if (!pcorerr.ok()) {
		warning("peerflow(%p): failed to create PC\n", pf);
		err = ENOENT;
		return err;
	}

	pf->peerConn = pcorerr.value();
	info("pf(%p): created PC=%p\n", pf, pf->peerConn.get());

	{
		struct sdp_loss_params lp;

		sdp_get_loss_params(&lp);
		pf->bwe_cap = lp.max_bitrate;
		pf_set_bwe_capped(pf, pf->call_type != ICALL_CALL_TYPE_VIDEO &&
				  pf->vstate == ICALL_VIDEO_STATE_STOPPED);
	}

	auopts.echo_cancellation = true;
	auopts.auto_gain_control = true;
	auopts.noise_suppression = true;
	
	pf->audio.source = factory->CreateAudioSource(auopts);
	pf->audio.track = factory->CreateAudioTrack("audio", pf->audio.source.get());
	if (g_pf.audio.muted)
		pf->audio.track->set_enabled(false);

	pf->cbr_det_local = new wire::CbrDetectorLocal();
	pf->cbr_det_remote = new wire::CbrDetectorRemote();

	if (pf->conv_type == ICALL_CONV_TYPE_ONEONONE) {
		tmr_start(&pf->tmr_cbr, TMR_CBR_INTERVAL, timer_cbr, pf);
	}
	webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::RtpSenderInterface>> aserr =
		pf->peerConn->AddTrack(pf->audio.track,
				       {webrtc::CreateRandomUuid()});
	if (aserr.ok()) {
		pf->rtpSender = aserr.value();
	}
	else {
		warning("createPC: failed to create audio track: %s\n",
			aserr.error().message());
		return ENOSYS;
	}

#if DOUBLE_ENCRYPTION
	if (pf->rtpSender && pf->conv_type == ICALL_CONV_TYPE_CONFERENCE && pf->keystore) {
		webrtc::scoped_refptr<wire::FrameEncryptor> encryptor;
		encryptor = new wire::FrameEncryptor(pf->userid_self,
						     FRAME_MEDIA_AUDIO);
		info("peerflow(%p): setting keystore on encryptor\n", pf);
		err = encryptor->SetKeystore(pf->keystore);
		if (err) {
			warning("pf(%p): failed to set keystore for "
				"encryptor (%m)\n",
				pf, err);
			return err;
		}
		info("peerflow(%p): setting frame encryptor on: %p\n", pf, pf->rtpSender.get());
		pf->rtpSender->SetFrameEncryptor(encryptor);
		info("peerflow(%p): setting frame encryptor on: %p done\n", pf, pf->rtpSender.get());
	} else
#endif
	if (pf->rtpSender && pf->conv_type == ICALL_CONV_TYPE_ONEONONE) {
		pf->rtpSender->SetFrameEncryptor(pf->cbr_det_local);
	}
	if (pf->call_type == ICALL_CALL_TYPE_VIDEO ||
	    pf->vstate != ICALL_VIDEO_STATE_STOPPED) {

		if (capture_source_stamp_enabled()) {
			/* Test mode: tag sinks with the local user */
			webrtc::scoped_refptr<wire::TaggedCaptureSource> tsrc =
				webrtc::make_ref_counted<wire::TaggedCaptureSource>(
					g_pf.video.src.get(),
					pf->userid_self,
					pf->clientid_self);

			pf->video.track = factory->CreateVideoTrack(
				 tsrc,
				 "vtrack");
		}
		else {
			pf->video.track = factory->CreateVideoTrack(
				 g_pf.video.src,
				 "vtrack");
		}

		pf->video.track->set_enabled(true);
		if (pf->conv_type == ICALL_CONV_TYPE_ONEONONE) {
			webrtc::scoped_refptr<webrtc::RtpSenderInterface> video_track =
				pf->peerConn->AddTrack(pf->video.track,
						       {webrtc::CreateRandomUuid()}).value();
		}

#if DOUBLE_ENCRYPTION
		if (pf->conv_type == ICALL_CONV_TYPE_CONFERENCE && pf->keystore) {
			webrtc::scoped_refptr<wire::FrameEncryptor> encryptor;
			encryptor = new wire::FrameEncryptor(pf->userid_self,
							     FRAME_MEDIA_VIDEO);
			err = encryptor->SetKeystore(pf->keystore);
			if (err) {
				warning("pf(%p): failed to set keystore for "
					"encryptor (%m)\n",
					pf, err);
				goto out;
			}
			pf->video.encryptor = encryptor;
		}
#endif
	}

 out:
	return err;
}


static void pf_destructor(void *arg)
{
	struct peerflow *pf = (struct peerflow *)arg;

	debug("pf(%p): destructor\n", pf);

	if (pf->pstn_adm) {
		pstn_adm_unregister(pf->convid, (void *)pf->pstn_adm.get());
		pf->pstn_adm = NULL;
	}

	if (pf->netStatsCb)
		pf->netStatsCb->setActive(false);
	tmr_cancel(&pf->tmr_stats);
	tmr_cancel(&pf->tmr_aulevel);
	tmr_cancel(&pf->tmr_gather);

	/* A pending GetStats holds its own reference, it is deleted
	 * when the last one goes */
	pf->netStatsCb = NULL;
	delete pf->recv_delay;
	pf->recv_delay = NULL;

	if (pf->red_id)
		red_state_unregister(pf->red_id);

	tmr_cancel(&pf->tmr_cbr);
	tmr_cancel(&pf->tmr_restart);
	tmr_cancel(&pf->tmr_nocand);
	pf->video.track = NULL;
	pf->audio.track = NULL;
	pf->audio.source = NULL;
	pf->dc.ch = NULL;

	run_mq_on_pf(pf, false);
	
	list_unlink(&pf->le);

	delete pf->offerOptions;
	delete pf->answerOptions;
	delete pf->config;
	delete pf->observer;

	pf->peerConn = NULL;
	pf->sdpObserver = NULL;
	pf->sdpRemoteObserver = NULL;
	pf->offerObserver = NULL;
	pf->answerObserver = NULL;
	pf->decoderAnswerObserver = NULL;
	pf->rtpSender = NULL;

	pf->video.encryptor = NULL;

	mem_deref(pf->keystore);
	mem_deref(pf->convid);
	mem_deref(pf->userid_self);
	mem_deref(pf->userid_remote);
	mem_deref(pf->clientid_self);
	mem_deref(pf->clientid_remote);
	mem_deref(pf->rec_path);
	mem_deref(pf->play_path);
	mem_deref(pf->cm);
	mem_deref(pf->stats);
	mem_deref(pf->msys_name);

	list_flush(&pf->cml.list);
	mem_deref(pf->cml.lock);

	list_flush(&pf->video.renderl);
}

/* Whether the audio sender sends RED, by WebRTC's rule: a RED codec with
 * its fmtp negotiated before the send codec (opus). The stats can't tell,
 * as they give the send codec's payload type with RED on too. With adaptive
 * RED (ours, after opus) the encoder's RedState says instead.
 * 1 = RED, 0 = no RED, -1 = no audio sender (yet).
 */
static int audio_send_red(
	const std::vector<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>>& trxs)
{
	for (const auto& trx: trxs) {
		webrtc::scoped_refptr<webrtc::RtpSenderInterface> tx = trx->sender();

		if (!tx || tx->media_type() != webrtc::MediaType::AUDIO)
			continue;

		bool red = false;
		for (const auto& codec: tx->GetParameters().codecs) {
			if (codec.name == "opus")
				return red ? 1 : 0;

			auto it = codec.parameters.find("");
			if (strcaseeq(codec.name.c_str(), "red")
			    && it != codec.parameters.end()
			    && !it->second.empty())
				red = true;
		}
	}

	return -1;
}

static void timer_stats(void *arg)
{
	struct peerflow *pf = (struct peerflow *)arg;
	std::vector<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>> trxs;

	if (!pf || !pf->peerConn)
		goto out;

	trxs = pf->peerConn->GetTransceivers();

	for(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> trx: trxs) {
		webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rx = trx->receiver();
		std::vector<webrtc::RtpSource> sources;

		if (rx) {
			sources = rx->GetSources();
		}
		if (trx->media_type() == webrtc::MediaType::AUDIO)
			pf->recv_delay->add(tmr_jiffies(), sources);
	}

	{
		std::shared_ptr<RedState> rs = red_state_find(pf->red_id);
		int red = rs ? rs->on.load() : -1;
		int rtt = pf->netStatsCb->pairRttMs();
		int rtcp_rtt = pf->netStatsCb->remoteRttMs();
		int delay = pf->recv_delay->excessMs(tmr_jiffies());

		pf->netStatsCb->setSendRed(red >= 0 ? red
					   : audio_send_red(trxs));
		if (rs) {
			rs->pair_rtt_ms = rtt;
			rs->rtcp_rtt_ms = rtcp_rtt;
			rs->recv_delay_ms = delay;
		}
		pf_update_ice_slow(pf, rtt, rtcp_rtt,
				   pf->netStatsCb->pairBweKbps(), delay);
	}
	pf->peerConn->GetStats(pf->netStatsCb.get());

 out:
	tmr_start(&pf->tmr_stats, TMR_STATS_INTERVAL, timer_stats, pf);
}

/* Sample the RFC 6464 levels of the received audio sources.
 * GetSources() only reports the level of the last packet of each
 * source, so sample often and let conf_member keep the peak.
 * Sources stay in the list for a while after their last packet
 * (e.g. when the SFT stops forwarding them), skip those.
 */
static void timer_aulevel(void *arg)
{
	struct peerflow *pf = (struct peerflow *)arg;
	std::vector<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>> trxs;
	webrtc::Timestamp now = webrtc::Timestamp::Zero();
	webrtc::RtpSourceType srctype;

	if (!pf || !pf->peerConn)
		goto out;

	trxs = pf->peerConn->GetTransceivers();
	now = webrtc::Clock::GetRealTimeClock()->CurrentTime();

	/* The SFT forwards on its own SSRCs and puts the sender's
	 * SSRC in the CSRC list, P2P packets carry no CSRCs.
	 */
	srctype = pf->conv_type == ICALL_CONV_TYPE_ONEONONE
		? webrtc::RtpSourceType::SSRC
		: webrtc::RtpSourceType::CSRC;

	for(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> trx: trxs) {
		webrtc::scoped_refptr<webrtc::RtpReceiverInterface> rx = trx->receiver();
		std::vector<webrtc::RtpSource> sources;

		if (!rx || rx->media_type() != webrtc::MediaType::AUDIO)
			continue;

		sources = rx->GetSources();

		lock_write_get(pf->cml.lock);
		for(webrtc::RtpSource src: sources) {
			struct conf_member *cm;
			uint8_t level;
			float flevel;

			if (src.source_type() != srctype)
				continue;
			if ((now - src.timestamp()).ms() > AULEVEL_SOURCE_MAX_AGE)
				continue;
			if (!src.audio_level())
				continue;

			if (pf->conv_type == ICALL_CONV_TYPE_ONEONONE)
				cm = pf->cm;
			else
				cm = conf_member_find_by_ssrca(&pf->cml.list,
							       src.source_id());
			if (!cm)
				continue;

			level = *src.audio_level();
			flevel = powf(10.0f, -level / 30.0f) * 255.0f;
			conf_member_set_audio_level(cm, (int)flevel);
		}
		lock_rel(pf->cml.lock);
	}

 out:
	tmr_start(&pf->tmr_aulevel, TMR_AULEVEL_INTERVAL, timer_aulevel, pf);
}

static int get_oneonone_aulevel(struct peerflow *pf,
				struct list *levell)
{
	struct conf_member *cm;
	struct audio_level *aulevel;
	int err = 0;

	if (!pf)
		return ENOENT;

	lock_write_get(pf->cml.lock);
	cm = pf->cm;
	if (!cm) {
		err = ENOENT;
		goto out;
	}

	conf_member_latch_audio_level(cm);
	if (cm->audio_level > AUDIO_LEVEL_FLOOR
	    || cm->audio_level_smooth > 0) {
		err = audio_level_alloc(&aulevel, levell, false,
					cm->userid,
					cm->clientid,
					cm->audio_level,
					cm->audio_level_smooth);
	}

 out:
	lock_rel(pf->cml.lock);

	return err;
}

static int peerflow_get_aulevel(struct iflow *iflow,
				struct list *levell)
{
	struct peerflow *pf = (struct peerflow *)iflow;
	struct audio_level *aulevel;
	struct le *le;
	struct stats_report stats;
	int err = 0;

	if (!levell)
		return EINVAL;

	stats_get_report(pf->stats, &stats);

	if (stats.audio_level > AUDIO_LEVEL_FLOOR ||
	    stats.audio_level_smooth > 0) {
		err = audio_level_alloc(&aulevel, levell, true,
					pf->userid_self, pf->clientid_self,
					stats.audio_level,
					stats.audio_level_smooth);
	}
	if (err)
		goto out;

	if (pf->conv_type == ICALL_CONV_TYPE_ONEONONE) {
		err = get_oneonone_aulevel(pf, levell);
	}
	else {	
		lock_write_get(pf->cml.lock);
		LIST_FOREACH(&pf->cml.list, le) {
			struct conf_member *cm = (struct conf_member *)le->data;

			if (!cm || !cm->active)
				continue;

			conf_member_latch_audio_level(cm);
			if (cm->userid && cm->clientid &&
			    (cm->audio_level > AUDIO_LEVEL_FLOOR
			     || cm->audio_level_smooth > 0)) {
				err = audio_level_alloc(&aulevel, levell, false,
							cm->userid,
							cm->clientid,
							cm->audio_level,
							cm->audio_level_smooth);
				if (err) {
					lock_rel(pf->cml.lock);
					goto out;
				}
			}
		}
		lock_rel(pf->cml.lock);
	}
	list_sort(levell, audio_level_list_cmp, pf);

 out:
	if (err)
		list_flush(levell);

	return err;
}

int peerflow_update_ssrc(struct iflow *iflow, uint32_t ssrca, uint32_t ssrcv)
{
	struct peerflow *pf = (struct peerflow *)iflow;

	if (!iflow)
		return EINVAL;

	(void)ssrca;

	pf->video.ssrc = ssrcv;
	if (pf->video.encryptor) {
		pf->video.encryptor->SetSsrc(ssrcv);
	}

	return 0;
}

int peerflow_alloc(struct iflow		**flowp,
		   const char           *msys_name,
		   const char		*convid,
		   const char		*userid_self,
		   const char		*clientid_self,
		   enum icall_conv_type	conv_type,
		   enum icall_call_type	call_type,
		   enum icall_vstate	vstate,
		   const char           *rec_path,
		   const char           *play_path,
		   void			*extarg)
{
	struct peerflow *pf;
	int err = 0;

	info("pf_alloc: initialized=%d msys_name=%s call_type=%d vstate=%s\n",
	     g_pf.initialized, msys_name, call_type, icall_vstate_name(vstate));
	if (!g_pf.initialized) {
		peerflow_init();
		if (!g_pf.initialized)
			return ENOSYS;
	}
	
	pf = (struct peerflow *) mem_zalloc(sizeof(*pf),
						  pf_destructor);
	if (!pf)
		return ENOMEM;
	iflow_set_functions(&pf->iflow,
			    peerflow_set_video_state,
			    peerflow_generate_offer,
			    peerflow_generate_answer,
			    peerflow_handle_offer,
			    peerflow_handle_answer,
			    peerflow_has_video,
			    peerflow_is_gathered,
			    NULL, // peerflow_enable_privacy
			    peerflow_set_call_type,
			    peerflow_get_audio_cbr,
			    peerflow_set_audio_cbr,
			    peerflow_set_remote_userclientid,
			    peerflow_add_turnserver,
			    peerflow_gather_all_turn,
			    peerflow_add_decoders_for_user,
			    peerflow_remove_decoders_for_user,
			    peerflow_sync_decoders,
			    peerflow_set_keystore,
			    peerflow_dce_send,
			    peerflow_stop_media,
			    peerflow_close,
			    peerflow_get_stats,
			    peerflow_get_aulevel,
			    peerflow_update_ssrc,
			    peerflow_debug);

	err = stats_alloc(&pf->stats, conv_type, pf);
	if (err) {
		goto out;
	}
	str_dup(&pf->msys_name, msys_name);
	str_dup(&pf->convid, convid);
	str_dup(&pf->userid_self, userid_self);
	str_dup(&pf->clientid_self, clientid_self);
	str_dup(&pf->rec_path, rec_path);
	str_dup(&pf->play_path, play_path);
	pf->conv_type = conv_type;
	pf->call_type = call_type;
	pf->vstate = vstate;
	pf->plain = sdp_audio_plain();
	if (pf->plain)
		info("pf(%p): plain audio (as release-10.5)\n", pf);

	/* No id: the remote SDP keeps red first, so WebRTC does the RED */
	pf->red_id = !pf->plain && sdp_get_adaptive_red() ?
		red_state_register() : 0;

	pf->config = new webrtc::PeerConnectionInterface::RTCConfiguration();
	pf->observer = new AvsPeerConnectionObserver(pf);

	err = lock_alloc(&pf->cml.lock);
	if (err)
		goto out;

#if 0
	pf->dc.ch = pf->pf->CreateDataChannel("calling-3.0", nullptr);
	if (!pf->dc.ch) {
		warning("peerflow_alloc: no data channel\n");
		err = ENOSYS;
		goto out;
	}

	pf->dc.observer = new DataChanObserver(pf, pf->dc.ch);
	pf->dc.ch->RegisterObserver(pf->dc.observer);
#endif
	pf->sdpObserver = new SdpObserver(pf);
	pf->addDecoderSdpObserver = new AddDecoderSdpObserver(pf);	
	pf->sdpRemoteObserver = new SdpRemoteObserver(pf);
	pf->offerObserver = new OfferObserver(pf);
	pf->answerObserver = new AnswerObserver(pf);
	pf->decoderAnswerObserver = new AnswerObserver(pf);
	
	lock_write_get(g_pf.lock);
	list_append(&g_pf.pfl, &pf->le, pf);
	lock_rel(g_pf.lock);

	pf->netStatsCb = webrtc::make_ref_counted<wire::NetStatsCallback>(
		pf, pf->stats);
	pf->recv_delay = new wire::RecvDelay(
		conv_type != ICALL_CONV_TYPE_CONFERENCE
		&& conv_type != ICALL_CONV_TYPE_CONFERENCE_MLS);

	tmr_start(&pf->tmr_stats, TMR_STATS_INTERVAL, timer_stats, pf);
	tmr_start(&pf->tmr_aulevel, TMR_AULEVEL_INTERVAL, timer_aulevel, pf);
 out:
	if (err)
		mem_deref(pf);
	else {
		if (flowp)
			*flowp = (struct iflow*)pf;
	}
		
	return err;
}

int peerflow_add_turnserver(struct iflow *iflow,
			    const char *url,
			    const char *username,
			    const char *password)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	webrtc::PeerConnectionInterface::IceServer server;

	if (!pf || !url)
		return EINVAL;

	if (!pf->config)
		return ENOSYS;

	info("pf(%p): add_turn: %s:%s:%s\n", pf, url, username, password);

	server.urls.push_back(url);
	//server.uri = std::string(url);
	server.username = std::string(username);
	server.password = std::string(password);
	server.tls_cert_policy =
		webrtc::PeerConnectionInterface::kTlsCertPolicyInsecureNoCheck;

	pf->config->servers.push_back(server);
	
	return 0;
}


bool peerflow_is_gathered(const struct iflow *iflow)
{
	const struct peerflow *pf = (const struct peerflow*)iflow;
	webrtc::PeerConnectionInterface::IceGatheringState state;
	
	if (!pf)
		return false;

	if (!pf->peerConn)
		return false;

	state = pf->peerConn->ice_gathering_state();
	info("pf(%p): is_gathered state %d\n", iflow, state);

	return pf->gathered;	
}



int peerflow_gather_all_turn(struct iflow *iflow, bool offer)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	webrtc::PeerConnectionInterface::SignalingState state;
	int err = 0;

	if (!pf)
		return EINVAL;

	pf->gathered = false;
	pf->video.negotiated = pf->call_type == ICALL_CALL_TYPE_VIDEO;
	
	if (!pf->peerConn) {
		err = create_pf(pf);
		if (err)
			goto out;
	}
	
	state = pf->peerConn->signaling_state();
	info("pf(%p): gather in signal state: %s offer=%d\n",
	     pf, signal_state_name(state), offer);

	if (offer) {
		webrtc::RTCErrorOr<webrtc::scoped_refptr<webrtc::DataChannelInterface>> ch_or_err;
		ch_or_err = pf->peerConn->CreateDataChannelOrError("calling-3.0",
								   nullptr);
		if (ch_or_err.ok()) {
			pf->dc.ch = ch_or_err.value();
			pf->dc.observer = new DataChanObserver(pf, pf->dc.ch);
			pf->dc.ch->RegisterObserver(pf->dc.observer);
		}
		else {
			warning("pf(%p): no data channel\n", pf);
		}

		pf->peerConn->CreateOffer(pf->sdpObserver, *pf->offerOptions);
	}
	else if (state == webrtc::PeerConnectionInterface::kHaveRemoteOffer)
		pf->peerConn->CreateAnswer(pf->sdpObserver, *pf->answerOptions);

out:
	return err;
}


bool peerflow_is_dcopen(struct peerflow *pf)
{
	if (!pf)
		return false;

	if (!pf->dc.ch)
		return false;
	
	return pf->dc.ch->state() == webrtc::DataChannelInterface::kOpen;
}

int peerflow_dcid(struct peerflow *pf)
{
	if (!pf)
		return -1;
	if (!pf->dc.ch)
		return -1;
	
	return pf->dc.ch->id();
}

int peerflow_dce_send(struct iflow *flow,
		      const uint8_t *data,
		      size_t len)
{
	struct peerflow *pf = (struct peerflow*)flow;
	if (!pf)
		return EINVAL;

	if (!pf->dc.ch) {
		warning("peerflow(%p): no data channel\n", pf);
		return ENOENT;
	}
	
	std::string txt((const char *)data, len);
	pf->dc.ch->Send(webrtc::DataBuffer(txt));

	return 0;
}


static void pf_acbr_handler(bool enabled, bool offer, void *arg)
{
	struct peerflow *pf = (struct peerflow*)arg;
	bool local_cbr;

	local_cbr = pf->audio.local_cbr;
	pf->audio.local_cbr = enabled;
	pf->audio.remote_cbr = enabled;

	if (offer) {
		/* If this is an offer, then we just need to set
		 * the local cbr
		 */
	}		
	else if (enabled && !local_cbr) {
		IFLOW_CALL_CB(pf->iflow, restarth,
			true, pf->iflow.arg);
	}
}

static void pf_norelay_handler(bool local, void *arg)
{
	struct peerflow *pf = (struct peerflow*)arg;

	IFLOW_CALL_CB(pf->iflow, norelayh, local, pf->iflow.arg);
}


static void pf_tool_handler(const char *tool, void *arg)
{
	struct peerflow *pf = (struct peerflow*)arg;
	char *tc = NULL, *v = NULL, *t = NULL;
	int major = 0, minor = 0;
	int err = 0;

	if (!pf || !tool)
		return;

	err = str_dup(&tc, tool);
	if (err) {
		warning("peerflow(%p): tool_handler: failed to copy tool\n", pf);
		return;
	}

	t = tc;
	v = strsep(&t, " ");
	if (v && t && strcmp(v, "sftd") == 0) {
		v = strsep(&t, ".");
		major = v ? atoi(v) : 0;
		if (v && t) {
			v = strsep(&t, ".");
			minor = v ? atoi(v) : 0;
		}
		pf->selective_audio = major >= 2;
		pf->selective_video = major > 2 || (major == 2 && minor >= 1);
		if (major == 4 && minor == 1) {
			pf->sdp_needs_munging = true;
		}

		info("peerflow(%p): set_sft_options: ver: %d.%d"
		     " selective_audio: %s selective_video: %s"
		     " sdp_needs_munging: %s\n",
		     pf,
		     major, minor,
		     pf->selective_audio ? "YES" : "NO",
		     pf->selective_video ? "YES" : "NO",
		     pf->sdp_needs_munging ? "YES" : "NO");

	}

	mem_deref(tc);
}


int peerflow_handle_offer(struct iflow *iflow,
			  const char *sdp_in)
{
	struct sdp_media *sdpm = NULL;
	struct sdp_media *newm = NULL;
	char cname[16];             /* common for audio+video */
	char msid[36];
	struct mbuf *mb;
	char *grpstr;
	char *gattrstr;
	char *label;	
	uint32_t ssrc;
	struct peerflow *pf = (struct peerflow*)iflow;
	webrtc::SessionDescriptionInterface *isdp;
	char *sdp_str = NULL;
	int err = 0;
	
	if (!pf || !sdp_in)
		return EINVAL;

	info("peerflow(%p): handle SDP-offer:\n"
	     "%s\n",
	     pf, sdp_in);
	
	sdp_check(sdp_in, false, true, pf_acbr_handler,
		  pf_norelay_handler, pf_tool_handler, pf);

	/* Remote SDP drives our encoder's ptime and bitrate. Plain audio
	 * takes it as it came, as release-10.5 did.
	 */
	if (pf->plain && !pf->sdp_needs_munging) {
		str_dup(&sdp_str, sdp_in);
	}
	else {
		if (pf->plain)
			err = sdp_munge(&sdp_str, sdp_in, pf->conv_type, true);
		else
			err = sdp_munge_audio(&sdp_str, sdp_in, pf->conv_type,
					      true, false,
					      pf->sdp_needs_munging,
					      pf->red_id);
		if (err) {
			warning("peerflow_handle_offer: failed to munge SDP: "
				"%m\n", err);
			return err;
		}
		info("peerflow(%p): handle SDP-offer-munged:\n"
		     "%s\n",
		     pf, sdp_str);
	}

	webrtc::SdpParseError parse_err;
	std::unique_ptr<webrtc::SessionDescriptionInterface> sdp =
		webrtc::CreateSessionDescription(webrtc::SdpType::kOffer,
						 sdp_str, &parse_err);
	mem_deref(sdp_str);

	if (sdp == nullptr) {
		warning("peerflow_handle_offer: failed to parse SDP: "
			"line=%s reason=%s\n",
			parse_err.line.c_str(), parse_err.description.c_str());
		err = EPROTO;
	}
	else {
		if (!pf->peerConn) {
			err = create_pf(pf);
			if (err)
				goto out;
		}

		info("peerflow(%p): setting remote description on pc=%p\n", pf, pf->peerConn.get());
		pf->peerConn->SetRemoteDescription(std::move(sdp),
						   pf->sdpRemoteObserver);
	}

out:
	return err;
}

int peerflow_handle_answer(struct iflow *iflow,
			   const char *sdp_in)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	char *sdp_str = NULL;
	int err = 0;
	
	if (!pf || !sdp_in)
		return EINVAL;

	info("peerflow(%p): handle SDP-answer:\n"
	     "%s\n",
	     pf, sdp_in);
	
	sdp_check(sdp_in, false, false, pf_acbr_handler,
		  pf_norelay_handler, pf_tool_handler, pf);

	/* Remote SDP drives our encoder's ptime and bitrate. Plain audio
	 * takes it as it came, as release-10.5 did.
	 */
	if (pf->plain) {
		str_dup(&sdp_str, sdp_in);
	}
	else {
		err = sdp_munge_audio(&sdp_str, sdp_in, pf->conv_type, false,
				      false, false, pf->red_id);
		if (err) {
			warning("peerflow_handle_answer: failed to munge SDP: "
				"%m\n", err);
			return err;
		}
		info("peerflow(%p): handle SDP-answer-munged:\n"
		     "%s\n",
		     pf, sdp_str);
	}

	webrtc::SdpParseError parse_err;
	std::unique_ptr<webrtc::SessionDescriptionInterface> sdp =
		webrtc::CreateSessionDescription(webrtc::SdpType::kAnswer,
						 sdp_str, &parse_err);
	mem_deref(sdp_str);

	if (sdp == nullptr) {
		warning("peerflow_handle_answer: failed to parse SDP: "
			"line=%s reason=%s\n",
			parse_err.line.c_str(), parse_err.description.c_str());
		err = EPROTO;
	}
	else {
		pf->peerConn->SetRemoteDescription(std::move(sdp),
					     pf->sdpRemoteObserver);
	}

	return err;
}


void peerflow_set_call_type(struct iflow *iflow,
			    enum icall_call_type call_type)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	if (!pf)
		return;

	pf->call_type = call_type;
}


bool peerflow_get_audio_cbr(const struct iflow *iflow, bool local)
{
	const struct peerflow *pf = (const struct peerflow*)iflow;
	if (!pf)
		return false;

	return local ? pf->audio.local_cbr : pf->audio.remote_cbr;	
}


void peerflow_set_audio_cbr(struct iflow *iflow, bool enabled)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	debug("peerflow(%p): setting cbr=%d\n", pf, enabled);

	if (!pf)
		return;

	/* If CBR is already set, do not reset mid-call */
	if (!pf->audio.local_cbr)
		pf->audio.local_cbr = enabled;
}


int peerflow_set_remote_userclientid(struct iflow *iflow,
				     const char *userid,
				     const char *clientid)
{
	int err = 0;
	char *label;
	struct conf_member *memb;
	struct peerflow *pf = (struct peerflow*)iflow;
	char userid_anon[ANON_ID_LEN];
	char clientid_anon[ANON_CLIENT_LEN];

	if (!pf)
		return EINVAL;

	info("peerflow(%p): set remote user %s.%s\n", pf,
		anon_id(userid_anon, userid),
		anon_client(clientid_anon, clientid));

	pf->userid_remote = (char *)mem_deref(pf->userid_remote);
	pf->clientid_remote = (char *)mem_deref(pf->clientid_remote);
	err = str_dup(&pf->userid_remote, userid);
	err |= str_dup(&pf->clientid_remote, clientid);

	if (pf->conv_type == ICALL_CONV_TYPE_ONEONONE) {
		pf->cm = (struct conf_member *)mem_deref(pf->cm);
		conf_member_alloc(&pf->cm, NULL,
				  (struct iflow *)pf,
				  pf->userid_remote,
				  pf->clientid_remote,
				  "_",
				  0,
				  0,
				  "");
	}

	return err;
}


static int peerflow_bundle_update(struct iflow *flow, const char *sdp)
{
	struct peerflow *pf = (struct peerflow *)flow;
	webrtc::scoped_refptr<webrtc::SetRemoteDescriptionObserverInterface> observer;
	std::unique_ptr<webrtc::SessionDescriptionInterface> isdp;

	info("peerflow_bundle_update(%p): sdp-bundle=\n%s\n", flow, sdp);

	isdp = sdp_interface(sdp, webrtc::SdpType::kOffer);
	if (!isdp) {
		warning("peerflow_bundle_update(%p): sdp failed\n", flow);
		return EPROTO;
	}

	std::string sdpoffer;
	
	isdp->ToString(&sdpoffer);
	info("peerflow_bundle_update(%p): sdp: %s\n", flow, sdpoffer.c_str());

	observer = new AddDecoderObserver(pf);
	pf->peerConn->SetRemoteDescription(std::move(isdp), observer);

	return 0;
}


int peerflow_add_decoders_for_user(struct iflow *iflow,
				   const char *userid,
				   const char *clientid,
				   const char *userid_hash,
				   uint32_t ssrca,
				   uint32_t ssrcv)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	char userid_anon[ANON_ID_LEN];
	char clientid_anon[ANON_CLIENT_LEN];
	char *label = NULL;
	struct conf_member *memb;
	int err = 0;

	if (!pf)
		return EINVAL;

	info("pf(%p): add_decoders_for_user: %s.%s ssrca: %u ssrcv: %u\n",
	     pf,
	     anon_id(userid_anon, userid),
	     anon_client(clientid_anon, clientid),
	     ssrca, ssrcv);
	lock_write_get(pf->cml.lock);
	memb = conf_member_find_active_by_userclient(&pf->cml.list, userid, clientid);
	/* Only allow the addition if the ssrcs don't match */
	if (memb && memb->ssrca == ssrca && memb->ssrcv == ssrcv) {
		err = 0;
		goto out;
	}

	if (memb)
		memb->active = false;

	uuid_v4(&label);
	
	err = conf_member_alloc(&memb, &pf->cml.list, (struct iflow *)pf,
				userid, clientid, userid_hash,
				ssrca, ssrcv, label);
	if (err)
		goto out;

 out:
	lock_rel(pf->cml.lock);
	mem_deref(label);

	return err;
}


int peerflow_remove_decoders_for_user(struct iflow *iflow,
				      const char *userid,
				      const char *clientid)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	char userid_anon[ANON_ID_LEN];
	char clientid_anon[ANON_CLIENT_LEN];
	struct conf_member *memb;

	if (!pf)
		return EINVAL;

	info("pf(%p): remove_decoders_for_user: %s.%s\n",
	     pf,
	     anon_id(userid_anon, userid),
	     anon_client(clientid_anon, clientid));

	lock_write_get(pf->cml.lock);
	memb = conf_member_find_active_by_userclient(&pf->cml.list, userid, clientid);
	if (memb)
		memb->active = false;
	lock_rel(pf->cml.lock);

	return 0;
}

int peerflow_sync_decoders(struct iflow *iflow)
{
	struct peerflow *pf = (struct peerflow *)iflow;
	char *sdp = NULL;
	int err = 0;

	info("pf(%p): sync_decoders selective_video=%d\n", pf, pf->selective_video);

	if (!pf)
		return EINVAL;

	/*
	if (!pf->selective_video) {
		str_dup(&sdp, pf->remoteSdp.c_str());
		err = bundle_update((struct iflow *)pf,
				    pf->conv_type,
				    !pf->selective_audio,
				    sdp,
				    &pf->cml.list,
				    peerflow_bundle_update);
		if (err)
			goto out;
	}
	*/
 out:
	mem_deref(sdp);

	return err;
}

static int peerflow_generate_offer_answer(struct iflow *iflow,
					  webrtc::SdpType type,
					  char *sdp,
					  size_t sz)
{
	struct sdp_session *sess = NULL;
	char *sdpstr = NULL;
	size_t len;
	int err = 0;
	const webrtc::SessionDescriptionInterface *isdp;

	struct peerflow *pf = (struct peerflow*)iflow;

	if (!pf || !sdp || !sz)
		return EINVAL;

	isdp = pf->peerConn->local_description();
	if (!isdp)
		return ENOENT;

	if (isdp->GetType() != type)
		return EPROTO;

	std::string sdp_str;

	if (isdp->ToString(&sdp_str)) {

		sdp_dup(&sess, pf->conv_type, sdp_str.c_str(), true);
		(void)sdp_session_set_lattr(sess, true, "tool", "%s", avs_version_str());		
		sdpstr = (char *)sdp_sess2str(sess);
		len = sdp_str.length();

		info("peerflow(%p): generate SDP-%s(%zu(%zu) bytes):\n"
		     "%s\n", pf,
		     type == webrtc::SdpType::kOffer ? "offer" : "answer",
		     len,
		     sz,
		     sdpstr);
	
		if (sz < len) {
			err = EIO;
			goto out;
		}

		str_ncpy(sdp, sdpstr, sz);
	}
	else {
		err = EIO;
	}
	
 out:
	mem_deref(sdpstr);
	mem_deref(sess);
	
	return err;	
}

int peerflow_generate_offer(struct iflow *iflow,
			    char *sdp, size_t sz)
{
	return peerflow_generate_offer_answer(iflow,
					      webrtc::SdpType::kOffer,
					      sdp,
					      sz);
}

int peerflow_generate_answer(struct iflow *iflow,
			     char *sdp, size_t sz)
{
	return peerflow_generate_offer_answer(iflow,
					      webrtc::SdpType::kAnswer,
					      sdp,
					      sz);
}

int peerflow_set_video_state(struct iflow *iflow, enum icall_vstate vstate)
{
	bool active;
	struct peerflow *pf = (struct peerflow*)iflow;

	info("pf(%p): set_video_state: %s\n", pf, icall_vstate_name(vstate));
	
	pf->vstate = vstate;
	
	switch (vstate) {
	case ICALL_VIDEO_STATE_STARTED:
	case ICALL_VIDEO_STATE_SCREENSHARE:
		active = true;
		break;

	default:
		active = false;
		break;
	}
	
	if (pf && pf->video.track)
		pf->video.track->set_enabled(active);

	pf_set_bwe_capped(pf, !active);


	return 0;
}

int peerflow_set_keystore(struct iflow *iflow,
			  struct keystore *keystore)
{
	struct peerflow *pf = (struct peerflow*)iflow;

	info("pf(%p): set_keystore ks:%p\n", pf, keystore);
	mem_deref(pf->keystore);
	pf->keystore = (struct keystore*)mem_ref(keystore);

	return 0;
}

void peerflow_close(struct iflow *iflow)
{
	struct peerflow *pf = (struct peerflow*)iflow;

	debug("pf(%p): close: peerConn=%p tid=%p\n",
	      pf, pf ? pf->peerConn.get() : NULL, pthread_self());
	
	if (!pf)
		return;

	tmr_cancel(&pf->tmr_stats);
	tmr_cancel(&pf->tmr_aulevel);
	pf->netStatsCb->setActive(false);
	if (pf->peerConn) {
		pf->peerConn->Close();
		debug("pf(%p): close: peerConn=%p closed\n",
		      pf, pf ? pf->peerConn.get() : NULL);
	}

	/* Ensure we empty the mqueue associated with this peerflow,
	 * BEFORE we return. This ensures that all entries in the mqueue,
	 * associated with this peerflow will finish execution
	 */
	run_mq_on_pf(pf, false);

	lock_write_get(g_pf.lock);
	mem_deref(pf);
	lock_rel(g_pf.lock);
}

bool peerflow_has_video(const struct iflow *iflow)
{
	const struct peerflow *pf = (const struct peerflow*)iflow;

	if (!pf || !pf->peerConn) {
		warning("pf(-): has_video: no peerflow\n");
		return false;
	}

	std::vector<webrtc::scoped_refptr<webrtc::RtpTransceiverInterface>> trxs;
	trxs = pf->peerConn->GetTransceivers();
	for(webrtc::scoped_refptr<webrtc::RtpTransceiverInterface> trx: trxs) {
		webrtc::MediaType mt = trx->media_type();
		debug("pf(%p): has_video: mt=%d\n", pf, mt);
		if (mt == webrtc::MediaType::VIDEO) {
			std::optional<webrtc::RtpTransceiverDirection>	dir;

			dir = trx->current_direction();
			if (dir) {
				switch (*dir) {
				case webrtc::RtpTransceiverDirection::kSendRecv:
				case webrtc::RtpTransceiverDirection::kSendOnly:
					return true;

				default:
					break;
				}
			}
		}
	}

	return false;
}


void peerflow_stop_media(struct iflow *iflow)
{
	struct peerflow *pf = (struct peerflow*)iflow;
	if (!pf)
		return;

	//peerconnection_audio_set_mute(true);

	IFLOW_CALL_CB(pf->iflow, stoppedh, pf->iflow.arg);
}


/* Test hook, see peerflow_set_render_tap */
static struct {
	peerflow_render_tap_h *taph;
	void *arg;
} g_render_tap = {NULL, NULL};

void peerflow_set_render_tap(peerflow_render_tap_h *taph, void *arg)
{
	g_render_tap.arg = arg;
	g_render_tap.taph = taph;
}

void peerflow_render_tap(struct peerflow *pf,
			 const struct avs_vidframe *frame,
			 const char *userid_remote,
			 const char *clientid_remote)
{
	char uid[128];
	char cid[128];

	if (!g_render_tap.taph || !pf)
		return;

	peerflow_test_resolve_self(pf->userid_self, pf->clientid_self,
				   uid, sizeof(uid), cid, sizeof(cid));

	g_render_tap.taph(frame,
			  uid, cid,
			  userid_remote, clientid_remote,
			  g_render_tap.arg);
}

/* hashed -> real self ids, see peerflow_test_register_self. Entries are
 * kept for the lifetime of the process (test only, a few per call).
 */
struct self_alias {
	struct self_alias *next;
	char *userid_hash;
	char *clientid_hash;
	char *userid_real;
	char *clientid_real;
};

static struct {
	pthread_mutex_t lock;
	struct self_alias *head;
} g_self_alias = {PTHREAD_MUTEX_INITIALIZER, NULL};

void peerflow_test_register_self(const char *userid_hash,
				 const char *clientid_hash,
				 const char *userid_real,
				 const char *clientid_real)
{
	struct self_alias *sa;

	if (!g_render_tap.taph && !capture_source_stamp_enabled())
		return;

	if (!userid_hash || !clientid_hash || !userid_real || !clientid_real)
		return;

	pthread_mutex_lock(&g_self_alias.lock);
	for (sa = g_self_alias.head; sa; sa = sa->next) {
		if (streq(sa->userid_hash, userid_hash) &&
		    streq(sa->clientid_hash, clientid_hash))
			break;
	}
	if (!sa) {
		sa = (struct self_alias *)calloc(1, sizeof(*sa));
		if (sa) {
			sa->userid_hash = strdup(userid_hash);
			sa->clientid_hash = strdup(clientid_hash);
			sa->userid_real = strdup(userid_real);
			sa->clientid_real = strdup(clientid_real);
			sa->next = g_self_alias.head;
			g_self_alias.head = sa;
		}
	}
	pthread_mutex_unlock(&g_self_alias.lock);
}

void peerflow_test_resolve_self(const char *userid, const char *clientid,
				char *userid_out, size_t userid_sz,
				char *clientid_out, size_t clientid_sz)
{
	struct self_alias *sa;

	str_ncpy(userid_out, userid ? userid : "", userid_sz);
	str_ncpy(clientid_out, clientid ? clientid : "", clientid_sz);

	if (!userid || !clientid)
		return;

	pthread_mutex_lock(&g_self_alias.lock);
	for (sa = g_self_alias.head; sa; sa = sa->next) {
		if (streq(sa->userid_hash, userid) &&
		    streq(sa->clientid_hash, clientid)) {
			str_ncpy(userid_out, sa->userid_real, userid_sz);
			str_ncpy(clientid_out, sa->clientid_real, clientid_sz);
			break;
		}
	}
	pthread_mutex_unlock(&g_self_alias.lock);
}

int peerflow_get_userid_for_ssrc(struct peerflow* pf,
				 uint32_t csrc,
				 bool video,
				 char **userid_real,
				 char **clientid_real,
				 char **userid_hash)
{
	struct conf_member *cm;
	int err = 0;

	if (!pf)
		return EINVAL;

	lock_write_get(pf->cml.lock);
	if (video)
		cm = conf_member_find_by_ssrcv(&pf->cml.list, csrc);
	else
		cm = conf_member_find_by_ssrca(&pf->cml.list, csrc);

	if (!cm) {
		err = ENOENT;
		goto out;
	}

	if (userid_real)
		err = str_dup(userid_real, cm->userid);
	if (clientid_real)
		err |= str_dup(clientid_real, cm->clientid);
	if (userid_hash)
		err |= str_dup(userid_hash, cm->userid_hash);
	if (err)
		goto out;

out:
	lock_rel(pf->cml.lock);
	return err;
}

int peerflow_inc_frame_count(struct peerflow* pf,
			     uint32_t csrc,
			     bool video,
			     uint32_t frames)
{
	char userid_anon[ANON_ID_LEN];
	char clientid_anon[ANON_CLIENT_LEN];
	struct conf_member *cm;
	int err = 0;

	if (!pf)
		return EINVAL;

	lock_write_get(pf->cml.lock);
	if (video)
		cm = conf_member_find_by_ssrcv(&pf->cml.list, csrc);
	else
		cm = conf_member_find_by_ssrca(&pf->cml.list, csrc);

	if (!cm) {
		err = ENOENT;
		goto out;
	}

	if (video)
		cm->video_frames += frames;
	else
		cm->audio_frames += frames;

	debug("FRAME(%p): %s.%s a: %u v: %u\n",
	      pf,
	      anon_id(userid_anon, cm->userid),
	      anon_client(clientid_anon, cm->clientid),
	      cm->audio_frames,
	      cm->video_frames);
out:
	lock_rel(pf->cml.lock);
	return err;
}

int peerflow_get_stats(struct iflow *flow,
		       struct stats_report *stats)
{
	struct peerflow *pf = (struct peerflow*)flow;
	int err = 0;
	
	if (!pf || !stats) {
		return EINVAL;
	}

	err = stats_get_report_snapshot(pf->stats, stats);
	
	return err;
}

int peerflow_debug(struct re_printf *pf, const struct iflow *flow)
{
	struct peerflow *peerflow = (struct peerflow*)flow;
	char userid_anon[ANON_ID_LEN];
	char clientid_anon[ANON_CLIENT_LEN];
	struct le *le;
	int err = 0;

	err = re_hprintf(pf, "\nPEERFLOW SUMMARY %p:\n", peerflow);
	if (err)
		goto out;

	LIST_FOREACH(&peerflow->cml.list, le) {
		struct conf_member *cm = (struct conf_member *)le->data;

		if (cm->active) {
			err = re_hprintf(pf, "stream user: %s.%s ssrca: %u ssrcv: %u aframes: %u vframes: %u\n",
				anon_id(userid_anon, cm->userid),
				anon_client(clientid_anon, cm->clientid),
				cm->ssrca, cm->ssrcv,
				cm->audio_frames, cm->video_frames);
			if (err)
				goto out;
		}
	}

out:
	return err;
}


