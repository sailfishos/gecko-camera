/*
 * Copyright (C) 2021-2022 Open Mobile Platform LLC.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301  USA
 */

#include <cstring>
#include <sstream>
#include <functional>
#include <algorithm>

#include <geckocamera-codec.h>
#include <droidmediacodec.h>
#include <droidmediaconstants.h>

#define LOG_TOPIC "droid-codec"
#include <geckocamera-utils.h>

#include "droid-common.h"

namespace gecko {
namespace codec {

using namespace std;
using namespace gecko::camera;

static const char *codecTypeToDroidMime(CodecType codecType)
{
    switch (codecType) {
    case VideoCodecVP8:
        return "video/x-vnd.on2.vp8";
    case VideoCodecVP9:
        return "video/x-vnd.on2.vp9";
    case VideoCodecH264:
        return "video/avc";
    case VideoCodecUnknown:
        break;
    }
    return NULL;
}

// Some producers include a few bytes of row alignment padding past the last
// chroma sample, so allow a small slack when matching the buffer size.
static const size_t kLayoutSlack = 64;

class DroidVideoFrameYUVMapper
{
public:
    DroidVideoFrameYUVMapper() : m_ready(false)
    {
    }

    bool setFormat(DroidMediaCodecMetaData *md, DroidMediaRect *rect)
    {
        DroidMediaColourFormatConstants c;
        droid_media_colour_format_constants_init(&c);

        reset();
        m_yOffset = 0;
        m_cbOffset = 0;
        m_crOffset = 0;
        m_requiredSize = 0;
        m_template = YCbCrFrame();
        m_halFormat = md->hal_format;
        m_visibleWidth = md->width;
        m_visibleHeight = rect->bottom - rect->top;
        m_template.width = m_visibleWidth;
        m_template.height = m_visibleHeight;
        m_defaultStride = 0;
        m_defaultSliceHeight = 0;
        m_sliceHeight = 0;
        m_nv12 = false;
        m_haveMetaStride = false;
#define _ALIGN_SIZE(sz, align) (((sz) + (align) - 1) & ~((align) - 1))
        if (md->hal_format == c.QOMX_COLOR_FormatYUV420PackedSemiPlanar32m) {
            unsigned int height = _ALIGN_SIZE(md->height, 32);
            m_template.yStride = m_template.cStride = _ALIGN_SIZE(md->width, 128);
            m_cbOffset = m_template.yStride * height;
            m_crOffset = m_cbOffset + 1;
            m_template.chromaStep = 2;
            m_sliceHeight = height;
        } else if (md->hal_format == c.OMX_COLOR_FormatYUV420SemiPlanar) {
            uint32_t stride = _ALIGN_SIZE(md->width, 16);
            uint32_t height = md->height;
            if (md->stride >= md->width && md->slice_height >= md->height) {
                stride = md->stride;
                height = md->slice_height;
                m_haveMetaStride = true;
            }
            m_defaultStride = stride;
            m_defaultSliceHeight = height;
            m_nv12 = true;
            setNV12Layout(stride, height);
        } else if (md->hal_format == c.OMX_COLOR_FormatYUV420Planar) {
            // md->height is the decoder-reported slice height. Aligning it
            // again can move the chroma planes past compact I420 buffers.
            uint32_t height = md->height;
            m_template.yStride = md->width;
            m_template.cStride = md->width / 2;
            m_cbOffset = m_template.yStride * height;
            m_crOffset = m_cbOffset + (m_template.yStride * height) / 4;
            m_template.chromaStep = 1;
            m_sliceHeight = height;
        } else {
            LOGE("Unsupported color format " << md->hal_format);
            return false;
        }
#undef _ALIGN_SIZE
        if (!m_nv12) {
            updatePointersAndRequiredSize();
        }
        m_ready = true;
        return true;
    }

    YCbCrFrame mapYCbCr(DroidMediaCodecData *decoded) const
    {
        YCbCrFrame frame = m_template;
        uint8_t *data = static_cast<uint8_t *>(decoded->data.data);
        frame.y  = data + (unsigned long)m_template.y;
        frame.cb = data + (unsigned long)m_template.cb;
        frame.cr = data + (unsigned long)m_template.cr;
        frame.timestampUs = decoded->ts / 1000;
        return frame;
    }

    // Codec2 may expose aligned NV12 buffers (for example 1024x512 for
    // 854x480) and the client-visible format contains neither the stride nor
    // the slice height. Recover them from the actual decoded buffer size.
    void adjustForBufferSize(size_t bufferSize)
    {
        if (!m_ready || !m_nv12 || !bufferSize) {
            return;
        }
        if (m_lastBufferSize == bufferSize) {
            return;
        }
        m_lastBufferSize = bufferSize;
        if (m_haveMetaStride) {
            return;
        }

        const size_t defaultRequired = nv12RequiredSize(
            m_defaultStride, m_defaultSliceHeight, m_visibleWidth, m_visibleHeight);
        const size_t defaultFull = nv12FullSize(m_defaultStride, m_defaultSliceHeight);
        const bool defaultMatches =
            (bufferSize >= defaultRequired && bufferSize - defaultRequired <= kLayoutSlack) ||
            (bufferSize >= defaultFull && bufferSize - defaultFull <= kLayoutSlack);
        if (defaultMatches) {
            return;
        }

        vector<pair<uint32_t, uint32_t> > layouts = findLayouts(bufferSize, true);
        if (layouts.empty()) {
            layouts = findLayouts(bufferSize, false);
        }
        if (layouts.size() == 1) {
            const uint32_t stride = layouts[0].first;
            const uint32_t sliceHeight = layouts[0].second;
            if (stride != m_template.yStride || sliceHeight != m_sliceHeight) {
                LOGI("Adjusted NV12 layout for buffer size " << bufferSize
                     << ": stride " << stride
                     << " slice height " << sliceHeight);
                setNV12Layout(stride, sliceHeight);
            }
        } else if (layouts.size() > 1) {
            LOGI("Ambiguous NV12 layout for buffer size " << bufferSize
                 << " (" << layouts.size() << " candidates)");
        }
    }

    size_t requiredSize() const
    {
        return m_requiredSize;
    }

    bool ready() const
    {
        return m_ready;
    }

    void reset()
    {
        m_ready = false;
        m_lastBufferSize = 0;
        m_nv12 = false;
        m_haveMetaStride = false;
    }

private:
    static size_t requiredPlaneSize(size_t offset,
                                    uint32_t stride,
                                    uint32_t width,
                                    uint32_t height,
                                    uint32_t step)
    {
        if (!width || !height) {
            return offset;
        }
        return offset + (height - 1) * stride + (width - 1) * step + 1;
    }

    static size_t nv12RequiredSize(uint32_t stride,
                                   uint32_t sliceHeight,
                                   uint32_t width,
                                   uint32_t height)
    {
        const size_t cbOffset = (size_t)stride * sliceHeight;
        const uint32_t chromaWidth = (width + 1) / 2;
        const uint32_t chromaHeight = (height + 1) / 2;
        const size_t cb = requiredPlaneSize(cbOffset, stride,
                                            chromaWidth, chromaHeight, 2);
        const size_t cr = requiredPlaneSize(cbOffset + 1, stride,
                                            chromaWidth, chromaHeight, 2);
        return max(cb, cr);
    }

    static size_t nv12FullSize(uint32_t stride, uint32_t sliceHeight)
    {
        return (size_t)stride * (sliceHeight + (sliceHeight + 1) / 2);
    }

    static vector<uint32_t> candidateAlignments(uint32_t value)
    {
        vector<uint32_t> result;
        if (!value) {
            return result;
        }
        for (uint32_t align = 2; align <= 16384; align <<= 1) {
            const uint32_t candidate = ((value + align - 1) / align) * align;
            if (candidate < value) {
                continue;
            }
            if (find(result.begin(), result.end(), candidate) == result.end()) {
                result.push_back(candidate);
            }
        }
        return result;
    }

    vector<pair<uint32_t, uint32_t> > findLayouts(size_t bufferSize,
                                                  bool wrapped) const
    {
        vector<pair<uint32_t, uint32_t> > layouts;
        const vector<uint32_t> strides = candidateAlignments(m_visibleWidth);
        const vector<uint32_t> slices = candidateAlignments(m_visibleHeight);
        for (vector<uint32_t>::const_iterator s = strides.begin();
             s != strides.end(); ++s) {
            if (*s < m_visibleWidth) {
                continue;
            }
            for (vector<uint32_t>::const_iterator v = slices.begin();
                 v != slices.end(); ++v) {
                if (*v < m_visibleHeight || *v > m_visibleHeight + 512) {
                    continue;
                }
                const size_t expected = wrapped
                    ? nv12RequiredSize(*s, *v, m_visibleWidth, m_visibleHeight)
                    : nv12FullSize(*s, *v);
                if (expected > bufferSize || bufferSize - expected > kLayoutSlack) {
                    continue;
                }
                const pair<uint32_t, uint32_t> layout(*s, *v);
                if (find(layouts.begin(), layouts.end(), layout) == layouts.end()) {
                    layouts.push_back(layout);
                }
            }
        }
        return layouts;
    }

    void setNV12Layout(uint32_t stride, uint32_t sliceHeight)
    {
        m_template.yStride = m_template.cStride = stride;
        m_template.chromaStep = 2;
        m_cbOffset = (size_t)stride * sliceHeight;
        m_crOffset = m_cbOffset + 1;
        m_sliceHeight = sliceHeight;
        updatePointersAndRequiredSize();
    }

    void updatePointersAndRequiredSize()
    {
        m_template.y = reinterpret_cast<const uint8_t *>(m_yOffset);
        m_template.cb = reinterpret_cast<const uint8_t *>(m_cbOffset);
        m_template.cr = reinterpret_cast<const uint8_t *>(m_crOffset);
        m_requiredSize = requiredPlaneSize(m_yOffset,
                                           m_template.yStride,
                                           m_template.width,
                                           m_template.height,
                                           1);
        m_requiredSize = max(m_requiredSize,
                             requiredPlaneSize(m_cbOffset,
                                               m_template.cStride,
                                               (m_template.width + 1) / 2,
                                               (m_template.height + 1) / 2,
                                               m_template.chromaStep));
        m_requiredSize = max(m_requiredSize,
                             requiredPlaneSize(m_crOffset,
                                               m_template.cStride,
                                               (m_template.width + 1) / 2,
                                               (m_template.height + 1) / 2,
                                               m_template.chromaStep));
    }

    YCbCrFrame m_template;
    size_t m_yOffset = 0;
    size_t m_cbOffset = 0;
    size_t m_crOffset = 0;
    size_t m_requiredSize = 0;
    size_t m_lastBufferSize = 0;
    uint32_t m_halFormat = 0;
    uint32_t m_visibleWidth = 0;
    uint32_t m_visibleHeight = 0;
    uint32_t m_defaultStride = 0;
    uint32_t m_defaultSliceHeight = 0;
    uint32_t m_sliceHeight = 0;
    bool m_ready;
    bool m_nv12 = false;
    bool m_haveMetaStride = false;
};

class DroidCodecManager : public CodecManager
{
public:
    DroidCodecManager() {};
    ~DroidCodecManager() {};
    bool init();

    bool videoEncoderAvailable(CodecType codecType);
    bool videoDecoderAvailable(CodecType codecType);

    bool createVideoEncoder(CodecType codecType, shared_ptr<VideoEncoder> &encoder);
    bool createVideoDecoder(CodecType codecType, shared_ptr<VideoDecoder> &decoder);

    static bool optionUseMediaBuffers();
};

class DroidVideoEncoder : public VideoEncoder
{
public:
    static shared_ptr<DroidVideoEncoder> create(CodecType codecType)
    {
        return make_shared<DroidVideoEncoder>(codecType);
    }
    explicit DroidVideoEncoder(CodecType codecType);
    ~DroidVideoEncoder();

    bool init(VideoEncoderMetadata metadata);
    bool encode(shared_ptr<const YCbCrFrame> frame, bool forceSync);

    void dataAvailable(DroidMediaCodecData *encoded);
    void error(string errorDescription);

private:
    static void error_cb(void *data, int err);
    static void signal_eos_cb(void *data);
    static void DataAvailableCallback(void *data, DroidMediaCodecData *encoded);

    CodecType m_codecType;
    DroidMediaCodecEncoderMetaData m_metadata;
    DroidMediaCodec *m_codec = nullptr;
    DroidMediaColourFormatConstants m_constants;
};

class DroidVideoDecoder : public VideoDecoder, public DroidObject
{
public:
    static shared_ptr<DroidVideoDecoder> create(CodecType codecType)
    {
        return make_shared<DroidVideoDecoder>(codecType);
    }
    explicit DroidVideoDecoder(CodecType codecType);
    ~DroidVideoDecoder();

    bool init(VideoDecoderMetadata metadata) override;
    bool decode(const uint8_t *data,
                size_t size,
                uint64_t timestampUs,
                FrameType frameType,
                void (*release)(void *),
                void *releaseData) override;
    void drain() override;
    void flush() override;
    void stop() override;

    void dataAvailable(DroidMediaCodecData *decoded);
    void configureOutput();
    void error(string errorDescription);

    bool ProcessMediaBuffer(DroidMediaBuffer *droidBuffer);

private:
    bool createCodec();

    static void dummyRelease(void *);

    static void data_available_cb(void *data, DroidMediaCodecData *decoded);
    static void error_cb(void *data, int err);
    static int size_changed_cb(void *data, int32_t width, int32_t height);
    static void signal_eos_cb(void *data);
    static bool buffer_created(void *data, DroidMediaBuffer *buffer);
    static void buffers_released(void *data);
    static bool frame_available(void *data, DroidMediaBuffer *buffer);

    CodecType m_codecType;
    DroidMediaCodecDecoderMetaData m_metadata;
    DroidMediaCodec *m_codec = nullptr;
    DroidVideoFrameYUVMapper m_mapper;
    DroidMediaBufferQueue *m_buffer_queue = nullptr;
    bool m_use_media_buffers = false;
    DroidGraphicBufferPool m_bufferPool;
};

bool DroidCodecManager::init()
{
    return droid_media_init();
}

bool DroidCodecManager::videoEncoderAvailable(CodecType codecType)
{
    DroidMediaCodecMetaData metadata;

    memset(&metadata, 0x0, sizeof (metadata));
    metadata.flags = static_cast<DroidMediaCodecFlags>(DROID_MEDIA_CODEC_HW_ONLY);
    metadata.type = codecTypeToDroidMime(codecType);

    if (metadata.type
            && droid_media_codec_is_supported(&metadata, true)) {
        LOGD(codecType << " true");
        return true;
    }
    LOGD(codecType << " false");
    return false;
}

bool DroidCodecManager::videoDecoderAvailable(CodecType codecType)
{
    DroidMediaCodecMetaData metadata;

    memset(&metadata, 0x0, sizeof (metadata));
    if (optionUseMediaBuffers()) {
        metadata.flags = static_cast<DroidMediaCodecFlags>(DROID_MEDIA_CODEC_HW_ONLY);
    } else {
        metadata.flags = static_cast<DroidMediaCodecFlags>(DROID_MEDIA_CODEC_HW_ONLY |
                                                           DROID_MEDIA_CODEC_NO_MEDIA_BUFFER);
    }
    metadata.type = codecTypeToDroidMime(codecType);

    if (metadata.type
            && droid_media_codec_is_supported(&metadata, false)) {
        LOGD(codecType << " true");
        return true;
    }
    LOGD(codecType << " false");
    return false;
}

bool DroidCodecManager::createVideoEncoder(CodecType codecType, shared_ptr<VideoEncoder> &encoder)
{
    LOGD("");
    encoder = DroidVideoEncoder::create(codecType);
    return true;
}

bool DroidCodecManager::createVideoDecoder(CodecType codecType, shared_ptr<VideoDecoder> &decoder)
{
    LOGD("");
    decoder = DroidVideoDecoder::create(codecType);
    return true;
}

// static
bool DroidCodecManager::optionUseMediaBuffers()
{
    if (DroidSystemInfo::envIsSet("GECKO_CAMERA_DROID_NO_MEDIA_BUFFER")) {
        return false;
    }
    if (DroidSystemInfo::envIsSet("GECKO_CAMERA_DROID_FORCE_MEDIA_BUFFER")) {
        return true;
    }

    DroidMediaColourFormatConstants c;
    droid_media_colour_format_constants_init (&c);

    // droidmedia on Android < 5 reports OMX_COLOR_FormatYUV420Flexible as 0
    return c.OMX_COLOR_FormatYUV420Flexible != 0
        && (DroidSystemInfo::get().cpuVendor == DroidSystemInfo::CpuVendor::MediaTek
            || DroidSystemInfo::get().cpuVendor == DroidSystemInfo::CpuVendor::Unisoc);
}

DroidVideoEncoder::DroidVideoEncoder(CodecType codecType)
    : m_codecType(codecType)
{
    LOGD("codecType " << codecType);
    memset(&m_metadata, 0, sizeof(m_metadata));
}

DroidVideoEncoder::~DroidVideoEncoder()
{
    if (m_codec) {
        LOGD("");

        droid_media_codec_stop(m_codec);
        droid_media_codec_destroy(m_codec);
    }
}

bool DroidVideoEncoder::init(VideoEncoderMetadata metadata)
{
    LOGV("Init encode");

    if (m_codec) {
        LOGE("Encoder already initialized");
        return false;
    }

    m_metadata.parent.flags =
        static_cast<DroidMediaCodecFlags>(DROID_MEDIA_CODEC_HW_ONLY);
    m_metadata.parent.type = codecTypeToDroidMime(m_codecType);

    // Check if this device supports the codec we want
    if (!m_metadata.parent.type
            || !droid_media_codec_is_supported(&m_metadata.parent, true)) {
        LOGE("Codec not supported: " << m_metadata.parent.type);
        return false;
    }

    if (m_codecType == VideoCodecH264) {
        // TODO: Some devices may not support this feature. A workaround is
        // to save AVCC data and put it before every IDR manually.
        m_metadata.codec_specific.h264.prepend_header_to_sync_frames = true;
    }

    m_metadata.parent.width = metadata.width;
    m_metadata.parent.height = metadata.height;
    m_metadata.parent.fps = metadata.framerate;
    m_metadata.bitrate = metadata.bitrate;
    m_metadata.stride = metadata.stride;
    m_metadata.slice_height = metadata.sliceHeight;
    m_metadata.meta_data = false;
    m_metadata.bitrate_mode = DROID_MEDIA_CODEC_BITRATE_CONTROL_CBR;

    droid_media_colour_format_constants_init (&m_constants);
    m_metadata.color_format = -1;

    {
        uint32_t supportedFormats[32];
        unsigned int nFormats = droid_media_codec_get_supported_color_formats(
                                    &m_metadata.parent, 1, supportedFormats, 32);

        LOGI("Found " << nFormats << " color formats supported:");
        for (unsigned int i = 0; i < nFormats; i++) {
            int fmt = static_cast<int>(supportedFormats[i]);
            LOGI("  " << std::hex << fmt << std::dec);
            // The list of formats is sorted in order of codec's preference,
            // so pick the first one supported.
            if (m_metadata.color_format == -1 &&
                    (fmt == m_constants.OMX_COLOR_FormatYUV420Planar ||
                     fmt == m_constants.OMX_COLOR_FormatYUV420SemiPlanar)) {
                m_metadata.color_format = fmt;
            }
        }
    }

    if (m_metadata.color_format == -1) {
        LOGE("No supported color format found");
        return false;
    }

    LOGI("InitEncode: Codec metadata prepared: " << m_metadata.parent.type
         << " width=" << m_metadata.parent.width
         << " height=" << m_metadata.parent.height
         << " fps=" << m_metadata.parent.fps
         << " bitrate=" << m_metadata.bitrate
         << " color_format=" << m_metadata.color_format);

    m_codec = droid_media_codec_create_encoder (&m_metadata);
    if (!m_codec) {
        LOGE("Failed to create the encoder");
        return false;
    }

    LOGI("Codec created for " << m_metadata.parent.type);
    {
        DroidMediaCodecCallbacks cb;
        memset(&cb, 0, sizeof(cb));
        cb.error = DroidVideoEncoder::error_cb;
        cb.signal_eos = DroidVideoEncoder::signal_eos_cb;
        droid_media_codec_set_callbacks(m_codec, &cb, this);
    }

    {
        DroidMediaCodecDataCallbacks cb;
        memset(&cb, 0, sizeof(cb));
        cb.data_available = DroidVideoEncoder::DataAvailableCallback;
        droid_media_codec_set_data_callbacks(m_codec, &cb, this);
    }

    LOGD("Starting the encoder..");
    int result = droid_media_codec_start(m_codec);
    if (result == 0) {
        droid_media_codec_stop(m_codec);
        droid_media_codec_destroy(m_codec);
        m_codec = nullptr;
        LOGE("Failed to start the encoder!");
        return false;
    }

    LOGD("Encoder started");
    return true;
}

bool DroidVideoEncoder::encode(shared_ptr<const YCbCrFrame> frame, bool forceSync)
{
    LOGV("Encode: timestamp=" << frame->timestampUs << " forceSync=" << forceSync);

    DroidMediaCodecData data;
    DroidMediaBufferCallbacks cb;

    if (!m_codec) {
        LOGE("Encoder is not initialized");
        return false;
    }

    // Copy the frame to contiguous memory buffer, assume it's I420 frame from Gecko.
    // TODO: Check if the input frame is already I420 and contiguous memory.
    //       Handle other formats as well.
    const unsigned y_size = frame->yStride * frame->height;
    const unsigned u_size = y_size / 4;
    const unsigned v_size = y_size / 4;
    uint8_t *buf;

    LOGV("plane sizes: " << y_size
         << " " << u_size
         << " " << v_size
         << " timestamp: " << frame->timestampUs
         << " forceSync: " << forceSync);

    buf = (uint8_t *)malloc (y_size + u_size + v_size);
    data.data.data = buf;
    data.data.size = y_size + u_size + v_size;

    memcpy(buf, frame->y, y_size);
    buf += y_size;
    if (m_metadata.color_format == m_constants.OMX_COLOR_FormatYUV420Planar) {
        memcpy(buf, frame->cb, u_size);
        buf += u_size;
        memcpy(buf, frame->cr, v_size);
    } else {
        const uint8_t *inpU = static_cast<const uint8_t *>(frame->cb);
        const uint8_t *inpV = static_cast<const uint8_t *>(frame->cr);
        for (unsigned i = 0; i < u_size + v_size; i += 2) {
            buf[i] = *inpU++;
            buf[i + 1] = *inpV++;
        }
    }

    data.ts = frame->timestampUs;
    data.sync = forceSync;

    cb.unref = free;
    cb.data = data.data.data;

    droid_media_codec_queue (m_codec, &data, &cb);

    return true;
}

#if 0
static void dump(uint8_t *p, size_t size)
{
    unsigned int i;

    for (i = 0; i < size; i++ ) {
        if (i && (i % 16) == 0) {
            printf("\n");
        }
        printf(" %.2x", *p++);
    }
    if (i % 16) {
        printf("\n");
    }
}
#else
#define dump(p, s) do {} while (0)
#endif

void DroidVideoEncoder::dataAvailable(DroidMediaCodecData *encoded)
{
    LOGV("encoded data at " << (const void *)encoded->data.data
         << " length " << encoded->data.size
         << " timestamp " << encoded->ts / 1000
         << (encoded->sync ? " sync" : ""));
    dump((uint8_t *)encoded->data.data, encoded->data.size);

    if (m_encoderListener) {
        FrameType ft = encoded->sync ? KeyFrame : DeltaFrame;
        m_encoderListener->onEncodedFrame((uint8_t *)encoded->data.data,
                                          encoded->data.size, encoded->ts / 1000, ft);
    }
}

void DroidVideoEncoder::error(string errorDescription)
{
    LOGE(errorDescription);

    if (m_encoderListener) {
        m_encoderListener->onEncoderError(errorDescription);
    }
}

void DroidVideoEncoder::error_cb(void *data, int err)
{
    DroidVideoEncoder *encoder = static_cast<DroidVideoEncoder *>(data);

    ostringstream errorDesc;
    errorDesc << "Hardware error " << err;
    encoder->error(errorDesc.str());
}

void DroidVideoEncoder::signal_eos_cb(void *data)
{
    LOGI("Encoder EOS");
}

void DroidVideoEncoder::DataAvailableCallback(void *data, DroidMediaCodecData *encoded)
{
    DroidVideoEncoder *encoder = static_cast<DroidVideoEncoder *>(data);
    encoder->dataAvailable(encoded);
}

DroidVideoDecoder::DroidVideoDecoder(CodecType codecType)
    : m_codecType(codecType)
{
    memset(&m_metadata, 0, sizeof(m_metadata));
}

DroidVideoDecoder::~DroidVideoDecoder()
{
    LOGD("");

    stop();

    if (m_metadata.codec_data.data) {
        free(m_metadata.codec_data.data);
    }
}

bool DroidVideoDecoder::init(VideoDecoderMetadata metadata)
{
    memset (&m_metadata, 0x0, sizeof (m_metadata));
    m_use_media_buffers = DroidCodecManager::optionUseMediaBuffers();

    if (m_use_media_buffers) {
        DroidMediaColourFormatConstants c;
        droid_media_colour_format_constants_init (&c);
        m_metadata.color_format = c.OMX_COLOR_FormatYUV420Flexible;
        m_metadata.parent.flags =
            static_cast <DroidMediaCodecFlags> (DROID_MEDIA_CODEC_HW_ONLY);
    } else {
        m_metadata.parent.flags =
            static_cast <DroidMediaCodecFlags> (DROID_MEDIA_CODEC_HW_ONLY |
                                                DROID_MEDIA_CODEC_NO_MEDIA_BUFFER);
    }
    m_metadata.parent.type = codecTypeToDroidMime(m_codecType);
    if (!m_metadata.parent.type) {
        LOGE("Unknown codec " << m_codecType);
        return false;
    }

    if (!droid_media_codec_is_supported(&m_metadata.parent, false)) {
        LOGE("Codec not supported: " << m_metadata.parent.type);
    }

    m_metadata.parent.width = metadata.width;
    m_metadata.parent.height = metadata.height;
    m_metadata.parent.fps = metadata.framerate;

    if (metadata.codecSpecific && metadata.codecSpecificSize
            && m_codecType == VideoCodecH264) {
        // Copy AVCC data
        m_metadata.codec_data.size = metadata.codecSpecificSize;
        m_metadata.codec_data.data = malloc(metadata.codecSpecificSize);
        if (!m_metadata.codec_data.data) {
            LOGE("Cannot allocate memory");
            return false;
        }
        memcpy(m_metadata.codec_data.data,
               metadata.codecSpecific, metadata.codecSpecificSize);
        LOGD("Got H264 codec data size: " << (metadata.codecSpecificSize));
    } else {
        m_metadata.codec_data.size = 0;
    }

    LOGI("Codec metadata:"
         << " type=" << m_metadata.parent.type
         << " width=" << m_metadata.parent.width
         << " height=" << m_metadata.parent.height
         << " fps=" << m_metadata.parent.fps
         << " extra=" << m_metadata.codec_data.size);
    return true;
}

bool DroidVideoDecoder::createCodec()
{
    m_codec = droid_media_codec_create_decoder (&m_metadata);
    if (!m_codec) {
        m_codec = nullptr;
        LOGE("Failed to create the decoder");
        return false;
    }

    {
        DroidMediaCodecCallbacks cb;
        memset(&cb, 0, sizeof(cb));
        cb.error = DroidVideoDecoder::error_cb;
        cb.size_changed = DroidVideoDecoder::size_changed_cb;
        cb.signal_eos = DroidVideoDecoder::signal_eos_cb;
        droid_media_codec_set_callbacks(m_codec, &cb, this);
    }

    m_buffer_queue = m_use_media_buffers ?
                    droid_media_codec_get_buffer_queue(m_codec) : nullptr;
    if (m_buffer_queue) {
        LOGI("Using media buffers");
        DroidMediaBufferQueueCallbacks cb;
        memset(&cb, 0, sizeof(cb));
        cb.buffers_released = DroidVideoDecoder::buffers_released;
        cb.buffer_created = DroidVideoDecoder::buffer_created;
        cb.frame_available = DroidVideoDecoder::frame_available;
        droid_media_buffer_queue_set_callbacks (m_buffer_queue, &cb, this);
    } else {
        LOGI("Not using media buffers");
        DroidMediaCodecDataCallbacks cb;
        memset(&cb, 0, sizeof(cb));
        cb.data_available = DroidVideoDecoder::data_available_cb;
        droid_media_codec_set_data_callbacks(m_codec, &cb, this);
        m_use_media_buffers = false;
    }

    if (!droid_media_codec_start (m_codec)) {
        droid_media_codec_destroy (m_codec);
        m_codec = nullptr;
        LOGE("Failed to start the decoder");
        return false;
    }

    configureOutput();

    LOGD("Decoder started for " << m_metadata.parent.type);

    return true;
}

bool DroidVideoDecoder::ProcessMediaBuffer(DroidMediaBuffer *droidBuffer)
{
    if (droidBuffer && m_decoderListener) {
        shared_ptr<GraphicBuffer> buffer = m_bufferPool.acquire(droidBuffer);
        if (buffer) {
            m_decoderListener->onDecodedGraphicBuffer(buffer);
            return true;
        } else {
            LOGE("Couldn't find the buffer in the buffer pool");
        }
    }

    return false;
}

void DroidVideoDecoder::buffers_released(void *data)
{
    DroidVideoDecoder *decoder = (DroidVideoDecoder *)data;
    decoder->m_bufferPool.clear();
}

bool DroidVideoDecoder::buffer_created(void *data, DroidMediaBuffer *buffer)
{
    DroidVideoDecoder *decoder = (DroidVideoDecoder *)data;
    return decoder->m_bufferPool.bind(decoder, buffer);
}

bool DroidVideoDecoder::frame_available(void *data, DroidMediaBuffer *buffer)
{
    DroidVideoDecoder *decoder = (DroidVideoDecoder *)data;
    return decoder->ProcessMediaBuffer(buffer);
}

// This is called when the user has not provided a release callback.
void DroidVideoDecoder::dummyRelease(void *)
{
}

bool DroidVideoDecoder::decode(const uint8_t *data,
                               size_t size,
                               uint64_t timestampUs,
                               FrameType frameType,
                               void (*release)(void *),
                               void *releaseData)
{
    DroidMediaBufferCallbacks cb;
    DroidMediaCodecData cdata;

    LOGV("Decode: timestamp=" << timestampUs << " frameType" << frameType);

    if (!m_codec && !createCodec()) {
        LOGE("Cannot create decoder");
        return false;
    }

    cdata.ts = timestampUs;
    cdata.sync = frameType == KeyFrame;
    cdata.data.size = size;
    cdata.data.data = (void *)(data);

    cb.data = releaseData;
    cb.unref = release ? release : DroidVideoDecoder::dummyRelease;

    // This blocks when the input queue is full
    droid_media_codec_queue (m_codec, &cdata, &cb);

    LOGV("Frame queued to decoder");

    return true;
}

void DroidVideoDecoder::drain()
{
    LOGD("");
    if (m_codec) {
        droid_media_codec_drain(m_codec);
    }
}

void DroidVideoDecoder::flush()
{
    LOGD("");
    if (m_codec) {
        droid_media_codec_flush(m_codec);
        stop();
    }
}

void DroidVideoDecoder::stop()
{
    LOGD("");
    if (m_codec) {
        LOGD("");
        droid_media_codec_drain(m_codec);
        m_mapper.reset();
        droid_media_codec_stop(m_codec);
        droid_media_codec_destroy(m_codec);
        m_buffer_queue = nullptr;
        m_codec = nullptr;
    }
}

void DroidVideoDecoder::configureOutput()
{
    DroidMediaCodecMetaData md;
    DroidMediaRect rect;

    memset (&md, 0x0, sizeof (md));
    memset (&rect, 0x0, sizeof (rect));

    droid_media_codec_get_output_info (m_codec, &md, &rect);
    LOGI("Configuring converter for"
         << " stride:" << md.width
         << " slice-height: " << md.height
         << " top: " << rect.top << " left:" << rect.left
         << " width: " << rect.right - rect.left
         << " height: " << rect.bottom - rect.top
         << " format: " << md.hal_format);
    if (!m_use_media_buffers) {
        m_mapper.setFormat(&md, &rect);
    }
}

void DroidVideoDecoder::error(string errorDescription)
{
    LOGE(errorDescription);

    if (m_decoderListener) {
        m_decoderListener->onDecoderError(errorDescription);
    }
}

void DroidVideoDecoder::dataAvailable(DroidMediaCodecData *decoded)
{
    if (m_decoderListener && m_mapper.ready()) {
        if (decoded->data.size > 0) {
            m_mapper.adjustForBufferSize(decoded->data.size);
        }
        if (!decoded->data.data || decoded->data.size < m_mapper.requiredSize()) {
            ostringstream errorDesc;
            errorDesc << "Decoded buffer too small: " << decoded->data.size
                      << " bytes, need at least " << m_mapper.requiredSize();
            error(errorDesc.str());
            return;
        }
        const YCbCrFrame frame = m_mapper.mapYCbCr(decoded);
        m_decoderListener->onDecodedYCbCrFrame(&frame);
    }
}

void DroidVideoDecoder::data_available_cb(void *data, DroidMediaCodecData *decoded)
{
    DroidVideoDecoder *decoder = static_cast<DroidVideoDecoder *>(data);
    decoder->dataAvailable(decoded);
}

int DroidVideoDecoder::size_changed_cb(void *data, int32_t width, int32_t height)
{
    DroidVideoDecoder *decoder = static_cast<DroidVideoDecoder *>(data);
    LOGI("Received size changed " << width << " x " << height);
    decoder->configureOutput();
    return 0;
}

void DroidVideoDecoder::signal_eos_cb(void *data)
{
    LOGI("Decoder EOS");

    DroidVideoDecoder *decoder = static_cast<DroidVideoDecoder *>(data);
    if (decoder && decoder->m_decoderListener) {
        decoder->m_decoderListener->onDecoderEOS();
    }
}

void DroidVideoDecoder::error_cb(void *data, int err)
{
    DroidVideoDecoder *decoder = static_cast<DroidVideoDecoder *>(data);

    ostringstream errorDesc;
    errorDesc << "Hardware error " << err;
    decoder->error(errorDesc.str());
}

static DroidCodecManager codecManagerDroid;

} // namespace codec
} // namespace gecko

extern "C" __attribute__((visibility("default")))
gecko::codec::CodecManager *gecko_codec_plugin_manager(void)
{
    gecko::codec::codecManagerDroid.init();
    return &gecko::codec::codecManagerDroid;
}
/* vim: set ts=4 et sw=4 tw=80: */
