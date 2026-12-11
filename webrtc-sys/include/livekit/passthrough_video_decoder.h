/*
 * Copyright 2026 LiveKit, Inc.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "api/environment/environment.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_decoder.h"
#include "api/video_codecs/video_decoder_factory.h"
#include "livekit/encoded_video_frame_buffer.h"

#ifdef LIVEKIT_TEST
#include "rust/cxx.h"
#endif

namespace livekit_ffi {

class PassthroughVideoDecoderFactory : public webrtc::VideoDecoderFactory {
 public:
  explicit PassthroughVideoDecoderFactory(
      std::vector<livekit::EncodedVideoCodec> codecs);
  ~PassthroughVideoDecoderFactory() override = default;

  std::vector<webrtc::SdpVideoFormat> GetSupportedFormats() const override;
  CodecSupport QueryCodecSupport(const webrtc::SdpVideoFormat& format,
                                 bool reference_scaling) const override;
  std::unique_ptr<webrtc::VideoDecoder> Create(
      const webrtc::Environment& env,
      const webrtc::SdpVideoFormat& format) override;

 private:
  std::vector<webrtc::SdpVideoFormat> supported_formats_;
};

#ifdef LIVEKIT_TEST
// Input steps for passthrough_decoder_for_test().
constexpr uint8_t kDecoderTestKey = 0;
constexpr uint8_t kDecoderTestDelta = 1;
constexpr uint8_t kDecoderTestMissingDelta = 2;
constexpr uint8_t kDecoderTestRequestKeyOnNext = 3;

// Result bits per decoded step.
constexpr uint8_t kDecoderTestEmitted = 1;
constexpr uint8_t kDecoderTestKeyframeRequested = 2;
constexpr uint8_t kDecoderTestPayloadMatched = 4;

rust::Vec<uint8_t> passthrough_decoder_for_test(
    rust::Slice<const uint8_t> steps);
#endif

}  // namespace livekit_ffi
