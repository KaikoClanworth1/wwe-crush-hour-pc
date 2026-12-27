// The last step of the mix, as an effect on the XAudio2 mastering voice: the user's master volume and a
// look-ahead peak limiter. The game mixes music, engines, crowd, commentary and effects at full scale; their sum
// goes well past 1.0, and Windows then cuts the peaks off (crackling). The limiter turns the mix down just before
// such a peak and lets it back up slowly, so nothing is cut off and quieter passages are untouched.
// PS2X_AUDIO_DUMP=<file>: also writes the mix before volume and limiter, and <file>.out the result (raw 48 kHz
// stereo float).
#pragma once
#include <xapobase.h>
#pragma comment(lib, "xapobase.lib")
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace ps2audio
{
    class __declspec(uuid("6B1E0C1B-8E4C-4B0B-9A58-3D7B6C0B7E11")) MixLimiter final : public CXAPOBase
    {
    public:
        static constexpr uint32_t kLook = 240; // 5 ms at 48 kHz
        static constexpr float kCeiling = 0.97f;

        MixLimiter() : CXAPOBase(&properties())
        {
            for (float &g : m_window)
                g = 1.0f;
            if (const char *path = std::getenv("PS2X_AUDIO_DUMP"); path && *path)
            {
                m_dump = std::fopen(path, "wb");
                m_dumpOut = std::fopen((std::string(path) + ".out").c_str(), "wb");
            }
        }
        ~MixLimiter() override
        {
            if (m_dump)
                std::fclose(m_dump);
            if (m_dumpOut)
                std::fclose(m_dumpOut);
        }

        void setVolume(float v) { m_volume.store(v, std::memory_order_relaxed); }

        STDMETHOD_(void, Process)(UINT32 inCount, const XAPO_PROCESS_BUFFER_PARAMETERS *in, UINT32 outCount,
                                  XAPO_PROCESS_BUFFER_PARAMETERS *out, BOOL enabled) override
        {
            if (inCount == 0 || outCount == 0)
                return;
            const float *src = static_cast<const float *>(in[0].pBuffer);
            float *dst = static_cast<float *>(out[0].pBuffer);
            const UINT32 frames = in[0].ValidFrameCount;
            const bool silent = in[0].BufferFlags == XAPO_BUFFER_SILENT;
            if (m_dump && !silent)
                std::fwrite(src, sizeof(float) * 2u, frames, m_dump);
            const float volume = enabled ? m_volume.load(std::memory_order_relaxed) : 1.0f;
            for (UINT32 i = 0; i < frames; ++i)
            {
                const float l = silent ? 0.0f : src[i * 2u] * volume;
                const float r = silent ? 0.0f : src[i * 2u + 1u] * volume;
                const float gain = nextGain(std::max(std::fabs(l), std::fabs(r)));
                float *slot = &m_delay[m_pos * 2u]; // the frame from kLook frames ago
                const float dl = slot[0], dr = slot[1];
                slot[0] = l;
                slot[1] = r;
                m_pos = (m_pos + 1u) % kLook;
                dst[i * 2u] = std::clamp(dl * gain, -1.0f, 1.0f);
                dst[i * 2u + 1u] = std::clamp(dr * gain, -1.0f, 1.0f);
            }
            if (m_dumpOut && !silent)
                std::fwrite(dst, sizeof(float) * 2u, frames, m_dumpOut);
            out[0].ValidFrameCount = frames;
            out[0].BufferFlags = XAPO_BUFFER_VALID;
        }

    private:
        static const XAPO_REGISTRATION_PROPERTIES &properties()
        {
            static const XAPO_REGISTRATION_PROPERTIES p = {
                __uuidof(MixLimiter), L"MixLimiter", L"", 1, 0,
                XAPO_FLAG_CHANNELS_MUST_MATCH | XAPO_FLAG_FRAMERATE_MUST_MATCH | XAPO_FLAG_BITSPERSAMPLE_MUST_MATCH |
                    XAPO_FLAG_BUFFERCOUNT_MUST_MATCH | XAPO_FLAG_INPLACE_SUPPORTED,
                1, 1, 1, 1};
            return p;
        }

        // Gain for the frame leaving the delay line. `m_hold` drops to the gain a new peak needs and only starts to
        // recover once that peak has left; its average over the look-ahead has then reached the needed gain when the
        // peak comes out, without a step in the gain.
        float nextGain(float peak)
        {
            const float need = peak > kCeiling ? kCeiling / peak : 1.0f;
            if (need <= m_hold)
            {
                m_hold = need;
                m_holdFor = kLook;
            }
            else if (m_holdFor > 0u)
                --m_holdFor;
            else
                m_hold = std::min(need, m_hold + (1.0f - m_hold) * kRelease);
            m_sum += static_cast<double>(m_hold) - m_window[m_windowPos];
            m_window[m_windowPos] = m_hold;
            m_windowPos = (m_windowPos + 1u) % kLook;
            return std::min(1.0f, static_cast<float>(m_sum / kLook));
        }

        static constexpr float kRelease = 1.0f / (0.15f * 48000.0f); // about 150 ms
        std::atomic<float> m_volume{1.0f};
        float m_delay[kLook * 2u] = {};
        float m_window[kLook] = {};
        double m_sum = kLook;
        float m_hold = 1.0f;
        uint32_t m_holdFor = 0, m_pos = 0, m_windowPos = 0;
        std::FILE *m_dump = nullptr, *m_dumpOut = nullptr;
    };
}
