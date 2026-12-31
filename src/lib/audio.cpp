#include <cstdio>
#include <platform/config.h>
#include <atomic>
#include <lib/audio.h>
#include <platform/cores.h>
#include <platform/log.h>
#include <platform/perf.h>
#include <platform/time.h>
#include <psp2/audioout.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace win32
{

namespace
{

// Hundredths of a decibel to a Q15 gain; -10000 and below is silence.
x86::sreg32 attenuationToGain(x86::sreg32 hundredthsDb)
{
    if (hundredthsDb <= -10000)
        return 0;
    if (hundredthsDb >= 0)
        return AudioDevice::s_unityGain;
    return x86::sreg32(std::pow(10.0f, float(hundredthsDb) / 2000.0f) * float(AudioDevice::s_unityGain) + 0.5f);
}

inline x86::sreg32 sampleValue(x86::reg8 sample)    { return (x86::sreg32(sample) - 128) * 256; }
inline x86::sreg32 sampleValue(x86::sreg16 sample)  { return sample; }

// Mixes up to `frames` output frames from at most `available` source frames starting at `index` in a
// ring of `ringFrames`, interpolating linearly between source frames. Advances index and phase and
// returns the number of source frames consumed.
template <typename Sample, x86::reg32 Channels>
x86::reg32 mixFrames(const Sample* ring, x86::reg32 ringFrames, x86::reg32& index, x86::reg32 available,
                     x86::reg32& phase, x86::reg32 step, x86::sreg32 gainLeft, x86::sreg32 gainRight,
                     x86::sreg32* out, x86::reg32 frames)
{
    x86::reg32 consumed = 0;
    for (x86::reg32 i = 0; i < frames && consumed < available; ++i, out += AudioDevice::s_channelCount)
    {
        const Sample* current = ring + index * Channels;
        const Sample* next = current;
        if (consumed + 1 < available)
            next = index + 1 == ringFrames ? ring : current + Channels;
        const x86::sreg32 fraction = x86::sreg32(phase >> 1);
        x86::sreg32 left = sampleValue(current[0]);
        left += ((sampleValue(next[0]) - left) * fraction) >> 15;
        x86::sreg32 right = left;
        if constexpr (Channels == 2)
        {
            right = sampleValue(current[1]);
            right += ((sampleValue(next[1]) - right) * fraction) >> 15;
        }
        out[0] += (left * gainLeft) >> 15;
        out[1] += (right * gainRight) >> 15;

        phase += step;
        x86::reg32 advance = phase >> 16;
        phase &= 0xffff;
        if (advance > available - consumed)
        {
            advance = available - consumed;
            phase = 0;
        }
        consumed += advance;
        index += advance;
        while (index >= ringFrames)
            index -= ringFrames;
    }
    return consumed;
}

// Advances index and phase like mixFrames without reading samples.
x86::reg32 skipFrames(x86::reg32 ringFrames, x86::reg32& index, x86::reg32 available,
                      x86::reg32& phase, x86::reg32 step, x86::reg32 frames)
{
    const x86::reg64 end = x86::reg64(phase) + x86::reg64(step) * frames;
    x86::reg32 consumed = x86::reg32(end >> 16);
    phase = x86::reg32(end & 0xffff);
    if (consumed >= available)
    {
        consumed = available;
        phase = 0;
    }
    index = (index + consumed) % ringFrames;
    return consumed;
}

// Rates SceAudioOut accepts on a BGM port.
const x86::reg32 s_portRates[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };
const x86::reg32 s_fallbackRate = 48000;
// Output block length.
const x86::reg32 s_blockMs = 20;

}

AudioDevice::AudioDevice()
    :   m_port(-1)
    ,   m_mutex("audio", false)
    ,   m_rate(0)
    ,   m_grain(0)
    ,   m_requestedRate(s_defaultRate)
    ,   m_running(false)
    ,   m_thread(nullptr)
{
    m_masterGain[0] = s_unityGain;
    m_masterGain[1] = s_unityGain;
    if (!configurePort(portRate(s_defaultRate)))
        return;
    m_running = true;
    m_thread = new pf::Thread("audio",&threadEntry, this, pf::Thread::PriorityHigh, 64 * 1024,
                              pf::cores::mask(pf::cores::Audio));
    m_thread->start();
}

AudioDevice::~AudioDevice()
{
    if (m_thread)
    {
        m_running = false;
        m_thread->join();
        delete m_thread;
    }
    if (m_port >= 0)
    {
        sceAudioOutOutput(m_port, nullptr);
        sceAudioOutReleasePort(m_port);
    }
}

x86::reg32 AudioDevice::portRate(x86::reg32 sampleRate)
{
    for (x86::reg32 rate : s_portRates)
    {
        if (rate == sampleRate)
            return rate;
    }
    return s_fallbackRate;
}

// A multiple of 64 frames (SceAudioOut granularity) close to s_blockMs.
x86::reg32 AudioDevice::grainFrames(x86::reg32 sampleRate)
{
    const x86::reg32 frames = (sampleRate * s_blockMs / 1000 + 63) & ~63u;
    return std::min(std::max<x86::reg32>(frames, SCE_AUDIO_MIN_LEN), s_maxGrain);
}

// Opens the port, or changes its rate. Audio thread, or the constructor before it starts.
bool AudioDevice::configurePort(x86::reg32 rate)
{
    const x86::reg32 grain = grainFrames(rate);
    int result;
    if (m_port < 0)
    {
        result = m_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
        if (m_port >= 0)
        {
            int volume[2] = { SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB };
            sceAudioOutSetVolume(m_port, SceAudioOutChannelFlag(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH),
                                 volume);
        }
    }
    else
    {
        result = sceAudioOutSetConfig(m_port, grain, rate, SCE_AUDIO_OUT_MODE_STEREO);
    }
    if (result < 0)
    {
        pf::logError("audio: output at %u Hz failed: 0x%08x", rate, result);
        return false;
    }
    pf::LockGuard guard(m_mutex);
    m_rate = rate;
    m_grain = grain;
    pf::logInfo("audio: output %u Hz, %u frames per block", rate, grain);
    return true;
}

void AudioDevice::setOutputRate(x86::reg32 sampleRate)
{
    m_requestedRate.store(sampleRate);
}

void AudioDevice::play(AudioBuffer* buffer, bool looping)
{
    pf::LockGuard guard(m_mutex);
    buffer->m_looping = looping;
    if (!buffer->m_playing)
    {
        buffer->m_playing = true;
        m_playingBuffers.push_back(buffer);
    }
}

void AudioDevice::stop(AudioBuffer* buffer)
{
    pf::LockGuard guard(m_mutex);
    buffer->m_playing = false;
    m_playingBuffers.erase(std::remove(m_playingBuffers.begin(), m_playingBuffers.end(), buffer), m_playingBuffers.end());
}

int AudioDevice::threadEntry(void* self)
{
    if (pf::perf::enabled())
        pf::perf::trackThread("audio");
    static_cast<AudioDevice*>(self)->run();
    return 0;
}

// sceAudioOutOutput returns once the port has room for the block, so the loop runs at the output rate and the
// buffers' play cursors advance in real time.
// Underrun counters (AudioBuffer::noteWrite / mixInto), logged by run().
std::atomic<x86::reg32> g_underrunEvents{0}, g_underrunFrames{0}, g_minAheadFrames{~0u};
// Every underrun frame since the start (never reset): winapp.cpp lock_boost_ab takes the difference per phase.
std::atomic<x86::reg32> g_underrunFramesTotal{0};
// Per buffer (size and rate), to tell EA's mixer buffer from streams that run out at a cue's end.
// played / written: source frames the output consumed from the buffer and frames the game wrote into it. For EA's
// mixer buffer played - written is the sound that was never mixed: the mixer that falls half a ring behind skips a
// whole ring (its rule at 0x8a7da9) and the output replays the old one, which the events above count only once.
// held: output frames left silent by audio_hold instead of playing old data.
struct UnderrunSlot { std::atomic<x86::reg32> key{0}, events{0}, writes{0}, played{0}, written{0}, held{0}; };
UnderrunSlot g_underrunSlots[4];
UnderrunSlot* underrunSlot(x86::reg32 key)
{
    for (UnderrunSlot& slot : g_underrunSlots)
    {
        x86::reg32 expected = 0;
        if (slot.key.load() == key || slot.key.compare_exchange_strong(expected, key))
            return &slot;
    }
    return nullptr;
}

// The slot of a buffer that has one (made by its first write or underrun), without making one: looping buffers
// the game never writes while they play (streams) must not use up the four slots.
UnderrunSlot* knownUnderrunSlot(x86::reg32 key)
{
    for (UnderrunSlot& slot : g_underrunSlots)
        if (slot.key.load() == key)
            return &slot;
    return nullptr;
}

// The audio_hold_ab line (set below, where the phases are defined).
static void (*holdPhaseLine)() = nullptr;

void AudioDevice::run()
{
    // timing_log: output level and playing buffers about every 5 s.
    const bool levels = pf::perf::enabled();
    x86::reg32 levelFrames = 0, lossFrames = 0;
    x86::reg32 peak = 0;
    double squares = 0.0;
    x86::reg32 fullScale = 0;
    x86::reg32 saturated = 0;
    while (m_running)
    {
        const x86::reg32 wanted = portRate(m_requestedRate.load());
        if (wanted != m_rate && !configurePort(wanted) && wanted != s_fallbackRate)
            configurePort(s_fallbackRate);
        const x86::reg32 samples = m_grain * s_channelCount;
        memset(m_accumulator, 0, samples * sizeof(m_accumulator[0]));
        {
            pf::LockGuard guard(m_mutex);
            for (std::vector<AudioBuffer*>::iterator it = m_playingBuffers.begin(); it != m_playingBuffers.end();)
            {
                if ((*it)->mixInto(m_accumulator, m_grain, m_rate, m_masterGain))
                    ++it;
                else
                    it = m_playingBuffers.erase(it);
            }
        }
        for (x86::reg32 i = 0; i < samples; ++i)
        {
            x86::sreg32 v = m_accumulator[i];
            m_output[i] = x86::sreg16(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
        }
        if (levels)
        {
            size_t playing;
            {
                pf::LockGuard guard(m_mutex);
                playing = m_playingBuffers.size();
            }
            for (x86::reg32 i = 0; i < samples; ++i)
            {
                const x86::sreg32 v = m_accumulator[i];
                const x86::reg32 magnitude = x86::reg32(v < 0 ? -v : v);
                peak = std::max(peak, magnitude);
                squares += double(v) * double(v);
                fullScale += v >= 32767 || v <= -32768;
                saturated += v > 32767 || v < -32768;
            }
            levelFrames += m_grain;
            if (levelFrames >= m_rate * 5)
            {
                const x86::reg32 minAhead = g_minAheadFrames.exchange(~0u);
                pf::logInfo("audio: peak %u rms %.0f full scale %u saturated %u over %u frames, %u buffers playing, "
                            "underruns %u (%u frames), least data ahead %d frames",
                            peak, std::sqrt(squares / (double(levelFrames) * s_channelCount)), fullScale, saturated,
                            levelFrames, unsigned(playing), unsigned(g_underrunEvents.exchange(0)),
                            unsigned(g_underrunFrames.exchange(0)), minAhead == ~0u ? -1 : int(minAhead));
                char slots[480];
                int n = 0;
                slots[0] = 0;
                for (UnderrunSlot& slot : g_underrunSlots)
                    if (slot.key.load() && n >= 0 && n < int(sizeof(slots)) - 48)
                        n += snprintf(slots + n, sizeof(slots) - n, " [key 0x%x: %u underruns, %u writes, played %u "
                                      "frames, written %u, held %u]", unsigned(slot.key.load()),
                                      unsigned(slot.events.exchange(0)), unsigned(slot.writes.exchange(0)),
                                      unsigned(slot.played.exchange(0)), unsigned(slot.written.exchange(0)),
                                      unsigned(slot.held.exchange(0)));
                pf::logInfo("audio: underruns by buffer:%s", slots);
                if (holdPhaseLine)
                    holdPhaseLine();
                levelFrames = 0;
                peak = 0;
                squares = 0.0;
                fullScale = 0;
                saturated = 0;
            }
        }
        // Without timing_log: one line per 10 s in which the game's mixer fell behind and old sound was heard again
        // (played - written of its buffer, see UnderrunSlot), so a player's log shows when the sound doubled.
        else if ((lossFrames += m_grain) >= m_rate * 10)
        {
            for (UnderrunSlot& slot : g_underrunSlots)
            {
                const x86::reg32 writes = slot.writes.exchange(0), played = slot.played.exchange(0);
                const x86::reg32 written = slot.written.exchange(0), events = slot.events.exchange(0);
                if (writes >= 100 && played > written + played / 50)
                    pf::logInfo("audio: old sound played again: %u of %u frames in %u s (%u gaps, buffer 0x%x)",
                                unsigned(played - written), unsigned(played), unsigned(lossFrames / m_rate),
                                unsigned(events), unsigned(slot.key.load()));
            }
            lossFrames = 0;
        }
        sceAudioOutOutput(m_port, m_output);
    }
}

AudioBuffer::AudioBuffer(AudioDevice* device, WinApplication* app, x86::reg32 bufferSize, const AudioFormat& format, bool primary)
    :   m_device(device)
    ,   m_bufferSize(bufferSize)
    ,   m_memmap(new MemMap(bufferSize, MemMap::Low, pf::perf::AllocSound))
    ,   m_data(&app->getMemory<x86::reg8>(m_memmap->getBlockStart()))
    ,   m_format(format)
    ,   m_position(0)
    ,   m_staleFrames(0)
    ,   m_aheadFrames(-1)
    ,   m_everWritten(false)
    ,   m_phase(0)
    ,   m_frequency(0)
    ,   m_volume(0)
    ,   m_pan(0)
    ,   m_playing(false)
    ,   m_looping(false)
    ,   m_primary(primary)
{
    m_gain[0] = AudioDevice::s_unityGain;
    m_gain[1] = AudioDevice::s_unityGain;
    // A new buffer is zeroed, as on Windows.
    memset(&app->getMemory<x86::reg8>(m_memmap->getBlockStart()), 0, m_bufferSize);
}

AudioBuffer::~AudioBuffer()
{
    m_device->stop(this);
    delete m_memmap;
}

void AudioBuffer::play(bool looping)
{
    m_device->play(this, looping);
}

void AudioBuffer::stop()
{
    m_device->stop(this);
}

bool AudioBuffer::playing() const
{
    pf::LockGuard guard(m_device->mutex());
    return m_playing;
}

x86::reg32 AudioBuffer::lock() const
{
    return m_memmap->getBlockStart();
}

void AudioBuffer::unlock()
{
    pf::LockGuard guard(m_device->mutex());
    m_staleFrames = 0;
}

// Underruns (crackle with many cars, user 2026-12-15): EA's mixer writes its looping buffer ahead of the play cursor.
// When the cursor passes the end of the newest data before the next write, the output replays an old lap. Counted for
// the "audio: ... underruns" line (timing_log).

// audio_hold_ab: frames written into a looping buffer, by phase (defined with the setting, below).
static void notePhaseWrite(x86::reg32 frames);

void AudioBuffer::noteWrite(x86::reg32 endOffset, bool wholeBuffer, x86::reg32 bytes)
{
    pf::LockGuard guard(m_device->mutex());
    const x86::reg32 frameBytes = m_format.frameBytes();
    if (!frameBytes || !m_bufferSize)
        return;
    const x86::reg32 ahead = wholeBuffer ? m_bufferSize : (endOffset + m_bufferSize - m_position) % m_bufferSize;
    m_aheadFrames = x86::sreg32(ahead / frameBytes);
    if (m_looping && !wholeBuffer)
        notePhaseWrite(bytes / frameBytes);
    m_everWritten = true;
    if (UnderrunSlot* slot = underrunSlot(m_bufferSize ^ (frequency() << 12)))
    {
        slot->writes.fetch_add(1);
        slot->written.fetch_add(bytes / frameBytes);
    }
}

// Setting audio_hold (default off, for the user's ear): a looping buffer the game writes ahead of the play cursor
// (EA's mixer) is played only as far as it has been written. When the mixer is late the output is silent until the
// next write instead of running into old data, the cursor waits at the end of the data, and the mixer therefore
// never falls half a ring behind: no ring is skipped and none is heard twice. The price is the silence itself
// (as long as the shortfall) and sound that runs late by it.
//
// Setting audio_hold_ab=N (test): audio_hold in every second window of N seconds, and the streamed buffers' frames
// per phase in the audio line ("audio_hold_ab: on: played / written / held | off: ..."), totals since the start:
// the sound lost with and without it inside one run (work/audio_hold_ab.py).
struct HoldPhase { std::atomic<x86::reg32> played{0}, written{0}, held{0}, windows{0}; };
static HoldPhase s_holdPhase[2];        // [0] hold on, [1] hold off
static int holdAbSeconds()
{
    static pf::LazyInt setting;
    return setting.get("audio_hold_ab", 0);
}
// 0 = a window with audio_hold, 1 = one without (only with audio_hold_ab).
static int holdAbPhase()
{
    static int s_last = -1;
    const int phase = int((pf::ticksUs() / 1000000 / uint64_t(holdAbSeconds())) & 1);
    if (phase != s_last)
    {
        s_last = phase;
        s_holdPhase[phase].windows.fetch_add(1);
    }
    return phase;
}
static void logHoldPhases()
{
    pf::logInfo("audio_hold_ab: on: played %u written %u held %u in %u windows | off: played %u written %u in %u "
                "windows (frames since the start, windows of %d s)",
                unsigned(s_holdPhase[0].played.load()), unsigned(s_holdPhase[0].written.load()),
                unsigned(s_holdPhase[0].held.load()), unsigned(s_holdPhase[0].windows.load()),
                unsigned(s_holdPhase[1].played.load()), unsigned(s_holdPhase[1].written.load()),
                unsigned(s_holdPhase[1].windows.load()), holdAbSeconds());
}
static void notePhaseWrite(x86::reg32 frames)
{
    if (holdAbSeconds() > 0)
    {
        holdPhaseLine = &logHoldPhases;
        s_holdPhase[holdAbPhase()].written.fetch_add(frames);
    }
}
static bool holdAtData()
{
    if (holdAbSeconds() > 0)
        return holdAbPhase() == 0;
    static pf::LazyBool setting;
    return setting.get("audio_hold", false);
}

// The output mixes a whole block (m_grain output frames, ~20 ms) at the start of each period, so the data up to one
// block past the play cursor is already committed, as the region between DirectSound's play and write cursors is.
// Reported as the write cursor, EA's mixer writes past it instead of aiming at the play cursor and being overtaken by
// the next block (setting audio_write_lead, default off: runs wl_* 2026-12-15, no change in underruns or fps).
x86::reg32 AudioBuffer::writeCursor() const
{
    static int s_lead = -1;
    if (s_lead < 0)
        s_lead = pf::Config::getBool("audio_write_lead", false) ? 1 : 0;
    pf::LockGuard guard(m_device->mutex());
    const x86::reg32 frameBytes = m_format.frameBytes();
    const x86::reg32 rate = m_device->m_rate;
    if (!s_lead || !frameBytes || !rate || !m_bufferSize || m_primary)
        return m_position;
    const x86::reg32 leadFrames = x86::reg32((x86::reg64(m_device->m_grain) * frequency() + rate - 1) / rate);
    return (m_position + leadFrames * frameBytes) % m_bufferSize;
}

x86::reg32 AudioBuffer::position() const
{
    pf::LockGuard guard(m_device->mutex());
    return m_position;
}

void AudioBuffer::setPosition(x86::reg32 offset)
{
    pf::LockGuard guard(m_device->mutex());
    m_position = offset - offset % m_format.frameBytes();
    m_phase = 0;
}

void AudioBuffer::setFormat(const AudioFormat& format)
{
    pf::LockGuard guard(m_device->mutex());
    m_format = format;
    m_position -= m_position % format.frameBytes();
    m_phase = 0;
    if (m_primary)
        m_device->setOutputRate(format.sampleRate);
}

void AudioBuffer::setVolume(x86::sreg32 volume)
{
    pf::LockGuard guard(m_device->mutex());
    m_volume = volume;
    updateGain();
}

void AudioBuffer::setPan(x86::sreg32 pan)
{
    pf::LockGuard guard(m_device->mutex());
    m_pan = pan;
    updateGain();
}

void AudioBuffer::setFrequency(x86::reg32 frequency)
{
    pf::LockGuard guard(m_device->mutex());
    m_frequency = frequency;
}

// Pan attenuates the opposite channel. The primary buffer's volume and pan apply to the whole mix.
void AudioBuffer::updateGain()
{
    x86::sreg32* gain = m_primary ? m_device->m_masterGain : m_gain;
    gain[0] = attenuationToGain(m_volume - std::max<x86::sreg32>(m_pan, 0));
    gain[1] = attenuationToGain(m_volume + std::min<x86::sreg32>(m_pan, 0));
}

bool AudioBuffer::mixInto(x86::sreg32* accumulator, x86::reg32 frames, x86::reg32 outputRate,
                          const x86::sreg32* masterGain)
{
    // Source frames per output frame, 16.16 fixed point.
    const x86::reg32 step = x86::reg32((x86::reg64(frequency()) << 16) / outputRate);
    const x86::reg32 frameBytes = m_format.frameBytes();
    const x86::reg32 ringFrames = m_bufferSize / frameBytes;
    x86::reg32 index = m_position / frameBytes;
    // Frames left before a non-looping buffer ends.
    const x86::reg32 available = m_looping ? ~x86::reg32(0) : ringFrames - index;
    // The primary buffer is only written as a write-primary stream; a lap without new data plays silent.
    const bool stale = m_primary && m_staleFrames >= ringFrames;
    const x86::sreg32 left = stale ? 0 : (m_gain[0] * masterGain[0]) >> 15;
    const x86::sreg32 right = stale ? 0 : (m_gain[1] * masterGain[1]) >> 15;
    // audio_hold: no further than the written data (the end-of-buffer check below keeps the real `available`).
    // Only a buffer the game keeps writing (a write within the last lap played): EA also plays a looping buffer of
    // the same size and rate that it wrote once (run snd8: held, it stood still for the whole race). Such a loop
    // plays on freely.
    const bool streamed = !m_primary && m_looping && m_everWritten && m_staleFrames < ringFrames;
    const bool hold = streamed && m_aheadFrames >= 0 && holdAtData();
    const x86::reg32 limit = hold ? std::min(available, x86::reg32(m_aheadFrames)) : available;
    x86::reg32 consumed;
    if (!left && !right)
        consumed = skipFrames(ringFrames, index, limit, m_phase, step, frames);
    else if (m_format.bitsPerSample == 16)
    {
        const x86::sreg16* ring = reinterpret_cast<const x86::sreg16*>(m_data);
        if (m_format.channels == 2)
            consumed = mixFrames<x86::sreg16, 2>(ring, ringFrames, index, limit, m_phase, step, left, right, accumulator, frames);
        else
            consumed = mixFrames<x86::sreg16, 1>(ring, ringFrames, index, limit, m_phase, step, left, right, accumulator, frames);
    }
    else
    {
        if (m_format.channels == 2)
            consumed = mixFrames<x86::reg8, 2>(m_data, ringFrames, index, limit, m_phase, step, left, right, accumulator, frames);
        else
            consumed = mixFrames<x86::reg8, 1>(m_data, ringFrames, index, limit, m_phase, step, left, right, accumulator, frames);
    }
    m_staleFrames = std::min(m_staleFrames + consumed, ringFrames);
    // Only a buffer the game keeps writing (run snd7: with the written-once loop counted too, "played" came out as
    // twice the output's frames).
    if (streamed)
        if (UnderrunSlot* slot = knownUnderrunSlot(m_bufferSize ^ (frequency() << 12)))
        {
            slot->played.fetch_add(consumed);
            HoldPhase* phase = holdAbSeconds() > 0 ? &s_holdPhase[holdAbPhase()] : nullptr;
            if (phase)
                phase->played.fetch_add(consumed);
            if (hold)
            {
                // Source frames this block wanted and did not get, as output frames.
                const x86::reg32 wanted = x86::reg32((x86::reg64(frames) * step) >> 16);
                if (wanted > consumed)
                {
                    const x86::reg32 silent = x86::reg32((x86::reg64(wanted - consumed) << 16) / step);
                    slot->held.fetch_add(silent);
                    if (phase)
                        phase->held.fetch_add(silent);
                }
            }
        }
    if (!m_primary && m_looping && m_aheadFrames >= 0)
    {
        if (x86::sreg32(consumed) > m_aheadFrames)
        {
            if (UnderrunSlot* slot = underrunSlot(m_bufferSize ^ (frequency() << 12)))
                slot->events.fetch_add(1);
            g_underrunEvents.fetch_add(1);
            g_underrunFrames.fetch_add(consumed - x86::reg32(m_aheadFrames));
            g_underrunFramesTotal.fetch_add(consumed - x86::reg32(m_aheadFrames));
            m_aheadFrames = -1;     // until the next write: count each starvation once
        }
        else
        {
            m_aheadFrames -= x86::sreg32(consumed);
            if (x86::reg32(m_aheadFrames) < g_minAheadFrames.load())
                g_minAheadFrames.store(x86::reg32(m_aheadFrames));
        }
    }
    m_position = index * frameBytes;
    if (consumed < available)
        return true;
    m_playing = false;
    m_phase = 0;
    return false;
}


}
