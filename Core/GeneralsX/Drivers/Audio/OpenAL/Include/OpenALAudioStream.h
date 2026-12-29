/*
**	Command & Conquer Generals Zero Hour(tm)
**	Copyright 2025 Electronic Arts Inc.
**
**	This program is free software: you can redistribute it and/or modify
**	it under the terms of the GNU General Public License as published by
**	the Free Software Foundation, either version 3 of the License, or
**	(at your option) any later version.
**
**	This program is distributed in the hope that it will be useful,
**	but WITHOUT ANY WARRANTY; without even the implied warranty of
**	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
**	GNU General Public License for more details.
**
**	You should have received a copy of the GNU General Public License
**	along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

// FILE: OpenALAudioStream.h //////////////////////////////////////////////////////////////////////////
// OpenALAudioStream implementation
// Author: Stephan Vedder, March 2025
#pragma once

#include "always.h"
#include "AudioDriver/IAudioStream.h"
#include <AL/al.h>
#include <stdint.h>
#include <functional>

#define AL_STREAM_BUFFER_COUNT 32

namespace GeneralsX
{
namespace Audio
{
namespace OpenAL
{

class OpenALAudioStream final : public GeneralsX::Audio::IAudioStream
{
public:
    OpenALAudioStream();
    ~OpenALAudioStream() override;

    // GeneralsX @bugfix 14/06/2026 The data callback now returns FALSE when the source
    // stream has reached true end-of-file (no more data will ever come), so update()
    // can let a finished one-shot speech reach a stable AL_STOPPED instead of endlessly
    // restarting its drained source. Returns TRUE on a normal refill or transient error.
    void setRequireDataCallback(std::function<bool()> callback) { m_requireDataCallback = callback; }
    ALuint getSource() const { return m_source; }
    // GeneralsX @bugfix 14/06/2026 True once the source stream signalled real EOF.
    bool isAtEnd() const { return m_endOfData; }

    bool bufferData(const uint8_t *data, size_t dataSize, GeneralsX::Audio::AudioSampleFormat format, int sampleRate, int channels) override;
    bool bufferData(const uint8_t *data, size_t data_size, ALenum format, int samplerate);
    bool isPlaying() override;
    void update() override;
    void reset() override;

    void play() override { alSourcePlay(m_source); }
    void pause() override { alSourcePause(m_source); }
    void stop() override { alSourceStop(m_source); }

    void setVolume(float vol) override { alSourcef(m_source, AL_GAIN, vol); }

protected:
    std::function<bool()> m_requireDataCallback = nullptr;
    bool m_endOfData = false; ///< GeneralsX: source stream signalled true EOF; stop restarting it
    int m_stalledProbes = 0;  ///< GeneralsX: consecutive EOF-probes that produced no new data
    ALuint m_source = 0;
    ALuint m_buffers[AL_STREAM_BUFFER_COUNT] = {};
    unsigned int m_current_buffer_idx = 0;
    unsigned int m_newBuffersQueued = 0;
};

} // namespace OpenAL
} // namespace Audio
} // namespace GeneralsX
