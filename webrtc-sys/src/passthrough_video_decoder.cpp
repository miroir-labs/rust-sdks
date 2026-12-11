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

#include "livekit/passthrough_video_decoder.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <modules/video_coding/codecs/av1/av1_svc_config.h>
#include "absl/strings/match.h"
#include "api/make_ref_counted.h"
#include "api/video/encoded_image.h"
#include "api/video/video_frame.h"
#include "api/video_codecs/av1_profile.h"
#include "api/video_codecs/sdp_video_format.h"
#include "api/video_codecs/video_decoder.h"
#include "livekit/encoded_video_frame_buffer.h"
#include "media/base/media_constants.h"
#include "modules/video_coding/codecs/vp9/include/vp9.h"
#include "modules/video_coding/include/video_error_codes.h"
#include "rtc_base/logging.h"
#include "rtc_base/time_utils.h"

#ifdef LIVEKIT_TEST
#include "api/environment/environment_factory.h"
#endif

namespace livekit_ffi {
namespace {

using livekit::EncodedFrameType;
using livekit::EncodedVideoCodec;
using livekit::EncodedVideoFrameBuffer;
using webrtc::DecodedImageCallback;
using webrtc::EncodedImage;
using webrtc::Environment;
using webrtc::SdpVideoFormat;
using webrtc::VideoDecoder;
using webrtc::VideoFrame;
using webrtc::VideoFrameType;

std::optional<EncodedVideoCodec> CodecFromFormat(const SdpVideoFormat& format) {
  if (absl::EqualsIgnoreCase(format.name, webrtc::kH264CodecName)) {
    return EncodedVideoCodec::kH264;
  }
  if (absl::EqualsIgnoreCase(format.name, webrtc::kVp8CodecName)) {
    return EncodedVideoCodec::kVP8;
  }
  if (absl::EqualsIgnoreCase(format.name, webrtc::kVp9CodecName)) {
    return EncodedVideoCodec::kVP9;
  }
  if (absl::EqualsIgnoreCase(format.name, webrtc::kAv1CodecName)) {
    return EncodedVideoCodec::kAV1;
  }
  return std::nullopt;
}

SdpVideoFormat MakeH264Format(const char* profile_level_id,
                              const char* packetization_mode) {
  return SdpVideoFormat(webrtc::kH264CodecName,
                        {{"level-asymmetry-allowed", "1"},
                         {"packetization-mode", packetization_mode},
                         {"profile-level-id", profile_level_id}});
}

class PassthroughVideoDecoder final : public VideoDecoder {
 public:
  explicit PassthroughVideoDecoder(EncodedVideoCodec codec) : codec_(codec) {}

  bool Configure(const Settings& /* settings */) override {
    need_keyframe_ = true;
    return true;
  }

  int32_t RegisterDecodeCompleteCallback(
      DecodedImageCallback* callback) override {
    callback_ = callback;
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Release() override {
    callback_ = nullptr;
    return WEBRTC_VIDEO_CODEC_OK;
  }

  int32_t Decode(const EncodedImage& input_image,
                 int64_t render_time_ms) override {
    return Decode(input_image, /*missing_frames=*/false, render_time_ms);
  }

  int32_t Decode(const EncodedImage& input_image,
                 bool missing_frames,
                 int64_t render_time_ms) override {
    if (!callback_) {
      RTC_LOG(LS_ERROR) << "PassthroughVideoDecoder callback is not registered";
      return WEBRTC_VIDEO_CODEC_UNINITIALIZED;
    }

    auto payload = input_image.GetEncodedData();
    const size_t payload_size = input_image.size();
    if (!payload || payload_size == 0 || payload_size > payload->size()) {
      return WEBRTC_VIDEO_CODEC_ERR_PARAMETER;
    }

    const bool is_keyframe =
        input_image._frameType == VideoFrameType::kVideoFrameKey;
    if (missing_frames) {
      need_keyframe_ = true;
    }

    const bool external_keyframe_requested =
        keyframe_request_flag_->exchange(false, std::memory_order_relaxed);

    if (need_keyframe_ && !is_keyframe) {
      return WEBRTC_VIDEO_CODEC_OK_REQUEST_KEYFRAME;
    }
    if (is_keyframe) {
      need_keyframe_ = false;
    }

    if (input_image._encodedWidth > 0 && input_image._encodedHeight > 0) {
      width_ = static_cast<int>(input_image._encodedWidth);
      height_ = static_cast<int>(input_image._encodedHeight);
    }

    const EncodedFrameType frame_type =
        is_keyframe ? EncodedFrameType::kKey : EncodedFrameType::kDelta;

    auto buffer = webrtc::make_ref_counted<EncodedVideoFrameBuffer>(
        width_, height_, codec_, frame_type, std::move(payload),
        keyframe_request_flag_, /*rate_control_state=*/nullptr, payload_size);
    buffer->set_stream_position(this, sequence_number_++);

    VideoFrame decoded_frame =
        VideoFrame::Builder()
            .set_video_frame_buffer(std::move(buffer))
            .set_rtp_timestamp(input_image.RtpTimestamp())
            .set_ntp_time_ms(input_image.ntp_time_ms_)
            .set_rotation(input_image.rotation_)
            .set_timestamp_us(render_time_ms * webrtc::kNumMicrosecsPerMillisec)
            .build();

    callback_->Decoded(decoded_frame, /*decode_time_ms=*/0, /*qp=*/std::nullopt);

    if (external_keyframe_requested && !is_keyframe) {
      return WEBRTC_VIDEO_CODEC_OK_REQUEST_KEYFRAME;
    }
    return WEBRTC_VIDEO_CODEC_OK;
  }

  DecoderInfo GetDecoderInfo() const override {
    DecoderInfo info;
    info.implementation_name = "LiveKit encoded passthrough";
    info.is_hardware_accelerated = true;
    return info;
  }

  const char* ImplementationName() const override {
    return "LiveKit encoded passthrough";
  }

 private:
  EncodedVideoCodec codec_;
  DecodedImageCallback* callback_ = nullptr;
  std::shared_ptr<std::atomic<bool>> keyframe_request_flag_ =
      std::make_shared<std::atomic<bool>>(false);
  int width_ = 1;
  int height_ = 1;
  uint64_t sequence_number_ = 0;
  bool need_keyframe_ = true;
};

}  // namespace

PassthroughVideoDecoderFactory::PassthroughVideoDecoderFactory(
    std::vector<EncodedVideoCodec> codecs) {
  std::vector<EncodedVideoCodec> seen;
  for (EncodedVideoCodec codec : codecs) {
    if (std::find(seen.begin(), seen.end(), codec) != seen.end()) {
      continue;
    }
    seen.push_back(codec);

    switch (codec) {
      case EncodedVideoCodec::kH264:
        for (const char* profile :
             {"42e01f", "42001f", "4d001f", "640c1f", "64001f"}) {
          supported_formats_.push_back(MakeH264Format(profile, "1"));
          supported_formats_.push_back(MakeH264Format(profile, "0"));
        }
        break;
      case EncodedVideoCodec::kVP8:
        supported_formats_.push_back(SdpVideoFormat(webrtc::kVp8CodecName));
        break;
      case EncodedVideoCodec::kVP9:
        for (const SdpVideoFormat& format :
             webrtc::SupportedVP9DecoderCodecs()) {
          supported_formats_.push_back(format);
        }
        break;
      case EncodedVideoCodec::kAV1:
        supported_formats_.push_back(SdpVideoFormat(
            SdpVideoFormat::AV1Profile0(),
            webrtc::LibaomAv1EncoderSupportedScalabilityModes()));
        break;
      case EncodedVideoCodec::kH265:
        RTC_LOG(LS_WARNING)
            << "PassthroughVideoDecoderFactory: H265 is not advertised";
        break;
    }
  }
}

std::vector<SdpVideoFormat>
PassthroughVideoDecoderFactory::GetSupportedFormats() const {
  return supported_formats_;
}

PassthroughVideoDecoderFactory::CodecSupport
PassthroughVideoDecoderFactory::QueryCodecSupport(
    const SdpVideoFormat& format,
    bool reference_scaling) const {
  auto codec = CodecFromFormat(format);
  if (!codec.has_value() ||
      (reference_scaling && *codec != EncodedVideoCodec::kVP9 &&
       *codec != EncodedVideoCodec::kAV1) ||
      !format.IsCodecInList(supported_formats_)) {
    return {/*is_supported=*/false, /*is_power_efficient=*/false};
  }
  return {/*is_supported=*/true, /*is_power_efficient=*/true};
}

std::unique_ptr<VideoDecoder> PassthroughVideoDecoderFactory::Create(
    const Environment& /* env */,
    const SdpVideoFormat& format) {
  auto codec = CodecFromFormat(format);
  if (!codec.has_value()) {
    return nullptr;
  }
  return std::make_unique<PassthroughVideoDecoder>(*codec);
}

#ifdef LIVEKIT_TEST
namespace {

class RecordingDecodedCallback final : public DecodedImageCallback {
 public:
  int32_t Decoded(VideoFrame& decoded_image) override {
    Decoded(decoded_image, std::nullopt, std::nullopt);
    return 0;
  }

  void Decoded(VideoFrame& decoded_image,
               std::optional<int32_t> /* decode_time_ms */,
               std::optional<uint8_t> /* qp */) override {
    auto buffer = decoded_image.video_frame_buffer();
    auto* encoded = EncodedVideoFrameBuffer::FromNative(buffer.get());
    if (encoded) {
      ++emitted;
      last_buffer = webrtc::scoped_refptr<EncodedVideoFrameBuffer>(encoded);
    }
  }

  int emitted = 0;
  webrtc::scoped_refptr<EncodedVideoFrameBuffer> last_buffer;
};

}  // namespace

rust::Vec<uint8_t> passthrough_decoder_for_test(
    rust::Slice<const uint8_t> steps) {
  PassthroughVideoDecoderFactory factory({EncodedVideoCodec::kH264});
  auto decoder =
      factory.Create(webrtc::CreateEnvironment(), SdpVideoFormat("H264"));
  VideoDecoder::Settings settings;
  settings.set_codec_type(webrtc::kVideoCodecH264);
  decoder->Configure(settings);

  RecordingDecodedCallback callback;
  decoder->RegisterDecodeCompleteCallback(&callback);

  // Oversized backing buffer (12 bytes) with effective EncodedImage::size() = 6
  // to verify payload_size() tracks EncodedImage::size() rather than capacity.
  const uint8_t backing[12] = {0, 0, 0, 1, 0x65, 0x88, 0xff, 0xff, 0xff, 0xff,
                               0xff, 0xff};
  constexpr size_t kEffectiveSize = 6;

  uint32_t rtp_ts = 0;
  bool request_key_next = false;
  rust::Vec<uint8_t> results;

  for (uint8_t step : steps) {
    if (step == kDecoderTestRequestKeyOnNext) {
      if (callback.last_buffer) {
        callback.last_buffer->request_keyframe();
      } else {
        request_key_next = true;
      }
      continue;
    }

    auto buf = webrtc::EncodedImageBuffer::Create(backing, sizeof(backing));
    EncodedImage image;
    image.SetEncodedData(buf);
    image.set_size(kEffectiveSize);
    image._encodedWidth = step == kDecoderTestKey ? 1280 : 0;
    image._encodedHeight = step == kDecoderTestKey ? 720 : 0;
    image._frameType = step == kDecoderTestKey ? VideoFrameType::kVideoFrameKey
                                               : VideoFrameType::kVideoFrameDelta;
    image.SetRtpTimestamp(rtp_ts += 3000);

    const int emitted_before = callback.emitted;
    const int32_t ret =
        decoder->Decode(image, step == kDecoderTestMissingDelta, 100);

    uint8_t flags = 0;
    if (callback.emitted > emitted_before) {
      flags |= kDecoderTestEmitted;
      if (callback.last_buffer &&
          callback.last_buffer->payload_size() == kEffectiveSize &&
          std::memcmp(callback.last_buffer->payload_data(), backing,
                      kEffectiveSize) == 0 &&
          callback.last_buffer->width() == 1280 &&
          callback.last_buffer->height() == 720) {
        flags |= kDecoderTestPayloadMatched;
      }
      if (request_key_next && callback.last_buffer) {
        callback.last_buffer->request_keyframe();
        request_key_next = false;
      }
    }
    if (ret == WEBRTC_VIDEO_CODEC_OK_REQUEST_KEYFRAME) {
      flags |= kDecoderTestKeyframeRequested;
    }
    results.push_back(flags);
  }
  return results;
}
#endif

}  // namespace livekit_ffi
