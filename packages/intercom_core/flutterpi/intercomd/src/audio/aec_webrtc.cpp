// SPDX-License-Identifier: MIT
// See include/syncn/aec_webrtc.h.

#include "syncn/aec_webrtc.h"

#include <new>

#include <api/scoped_refptr.h>
#include <modules/audio_processing/include/audio_processing.h>

struct syncn_wapm {
    rtc::scoped_refptr<webrtc::AudioProcessing> apm;
    webrtc::StreamConfig                        stream;
    size_t                                      chunk;   // samples per 10 ms
};

extern "C" syncn_wapm *syncn_wapm_create(int rate, const syncn_wapm_config *cfg)
{
    if ((rate != 8000 && rate != 16000) || !cfg)
        return nullptr;

    webrtc::AudioProcessing::Config c;
    // AEC3: built by APM itself when the echo canceller is on and mobile
    // mode is off (no factory needed; see the 2026-09-17 wrapper's notes).
    c.echo_canceller.enabled     = true;
    c.echo_canceller.mobile_mode = false;
    c.high_pass_filter.enabled   = cfg->high_pass;

    c.noise_suppression.enabled = cfg->ns_level > 0;
    switch (cfg->ns_level) {
    case 1:  c.noise_suppression.level = webrtc::AudioProcessing::Config::NoiseSuppression::kLow;      break;
    case 3:  c.noise_suppression.level = webrtc::AudioProcessing::Config::NoiseSuppression::kHigh;     break;
    case 4:  c.noise_suppression.level = webrtc::AudioProcessing::Config::NoiseSuppression::kVeryHigh; break;
    default: c.noise_suppression.level = webrtc::AudioProcessing::Config::NoiseSuppression::kModerate; break;
    }

    // AGC2, not AGC1: AGC1's gain knobs measured inert in this library
    // family on 2026-09-17. AGC2 runs after AEC3, so it lifts the talker and
    // not the echo AEC3 already removed.
    c.gain_controller1.enabled = false;
    c.gain_controller2.enabled = cfg->agc_adaptive || cfg->fixed_gain_db > 0.0f;
    c.gain_controller2.fixed_digital.gain_db =
        cfg->fixed_gain_db < 0.0f ? 0.0f : (cfg->fixed_gain_db > 50.0f ? 50.0f : cfg->fixed_gain_db);
    c.gain_controller2.adaptive_digital.enabled = cfg->agc_adaptive;

    rtc::scoped_refptr<webrtc::AudioProcessing> apm = webrtc::AudioProcessingBuilder().Create();
    if (!apm)
        return nullptr;
    apm->ApplyConfig(c);

    syncn_wapm *w = new (std::nothrow) syncn_wapm();
    if (!w)
        return nullptr;
    w->apm    = apm;
    w->stream = webrtc::StreamConfig(rate, 1);
    w->chunk  = static_cast<size_t>(rate / 100);
    return w;
}

extern "C" void syncn_wapm_destroy(syncn_wapm *w)
{
    delete w;
}

extern "C" bool syncn_wapm_render(syncn_wapm *w, const int16_t *far, size_t samples)
{
    if (!w || !far || samples % w->chunk)
        return false;
    int16_t scratch[480];
    if (w->chunk > sizeof scratch / sizeof scratch[0])
        return false;
    for (size_t off = 0; off < samples; off += w->chunk) {
        // Render output is not used; a scratch buffer keeps `far` const.
        if (w->apm->ProcessReverseStream(far + off, w->stream, w->stream, scratch)
            != webrtc::AudioProcessing::kNoError)
            return false;
    }
    return true;
}

extern "C" bool syncn_wapm_capture(syncn_wapm *w, int16_t *near_end, size_t samples, int delay_ms)
{
    if (!w || !near_end || samples % w->chunk)
        return false;
    for (size_t off = 0; off < samples; off += w->chunk) {
        w->apm->set_stream_delay_ms(delay_ms < 0 ? 0 : delay_ms);
        if (w->apm->ProcessStream(near_end + off, w->stream, w->stream, near_end + off)
            != webrtc::AudioProcessing::kNoError)
            return false;
    }
    return true;
}
