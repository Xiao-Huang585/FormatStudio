#include "FFmpeg.h"

// 原生 FFmpeg C API（仅用于低级操作：sws/swr/metadata）
extern "C" {
#include <libavutil/pixdesc.h>
#include <libavutil/channel_layout.h>
#include <libavutil/audio_fifo.h>
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/imgutils.h>
#include <libavformat/avio.h>
#include <libavutil/cpu.h>
#include <libavformat/avformat.h>
#include <libavutil/log.h>
}

#include <cmath>
#include <chrono>
#include <algorithm>
#include <utility>
#include "functions.h"

FFmpeg *ffmpeg = nullptr;

// FFmpeg 内部日志转发到 logcat（用于调试编码器 EINVAL 根因）
static void ffmpegLogToLogcat(void *ptr, int level, const char *fmt, va_list vl)
{
    if (level > AV_LOG_WARNING) return; // 只转发 WARNING 及更严重
    char buf[1024] = {0};
    vsnprintf(buf, sizeof(buf), fmt, vl);
    LOGD("ffmpeg[%d]: %s", level, buf);
}

// ============================
// 构造/析构
// ============================
FFmpeg::FFmpeg(androidOutStream &os, androidInStream &is)
        : cout(os), cin(is), outPath_(g_downloadDir + "/default.mp4"), encodeThreads(2) {
    av_log_set_level(AV_LOG_DEBUG);
    av_log_set_callback(ffmpegLogToLogcat);
}

FFmpeg::~FFmpeg() {
    close();
}

// ============================
// 关闭并释放资源（avcpp RAII 自动处理大部分）
// ============================
void FFmpeg::close() {
    streamCopy_      = false;
    remuxAll_        = false;
    streamCopyIndex_ = -1;
    encodeThreads    = 2;
    streamCopyMap_.clear();
    if (swrCtx_) {
        swr_free(&swrCtx_);
        swrCtx_ = nullptr;
    }
    vdec_ = av::VideoDecoderContext();
    adec_ = av::AudioDecoderContext();

    // 重置输出侧编码器与流（确保下次初始化从干净状态开始）
    venc_ = av::VideoEncoderContext();
    aenc_ = av::AudioEncoderContext();
    outVStream_ = av::Stream();
    outAStream_ = av::Stream();

    videoStreamIndex_ = -1;
    audioStreamIndex_ = -1;
    isPicture_        = false;

    if (fmtCtx_.isOpened()) {
        fmtCtx_.close();
    }

    if (outFmtCtx_.isOpened()) {
        outFmtCtx_.close();
    }

    outPath_ = g_downloadDir + "/default.mp4";
    url_.clear();
    opened_ = false;
}

// ============================
// 打开输入媒体文件
// ============================
int FFmpeg::openInput(const char* url) {

    auto getEncodeThreads = []() -> uint8_t {
        auto checkFile = []() -> bool {
            if (!std::filesystem::exists("/data/user/0/com.kgmdecoder.app/files/config.dat")) {
                std::ofstream f("/data/user/0/com.kgmdecoder.app/files/config.dat");
                f << "0" << std::endl;
                f << "2" << std::endl;
                return false;
            }
            return true;
        };
        if (!checkFile()) {
            return 2;
        }
        std::fstream f("/data/user/0/com.kgmdecoder.app/files/config.dat");
        std::string line;
        std::getline(f, line);
        std::getline(f, line);
        if (line.empty()) return 2;
        std::string target = "";
        for (size_t i = 0; i < line.size(); i++) {
            if ('0' <= line[i] && line[i] <= '9') target.push_back(line[i]);
            else return 2;
        }
        if (target.empty()) return 2;
        int c = std::stoi(target);
        if (c < 1) return 2;
        return c <= av_cpu_count() ? (uint8_t)c : (uint8_t)av_cpu_count();
    };

    if (!url || !url[0]) {
        return -EINVAL;
    }

    close();

    encodeThreads = getEncodeThreads();

    std::error_code ec;

    fmtCtx_.openInput(url, ec);
    if (ec) {
        cout << String("打开文件失败: ", "Failed to open file: ") << ec.message() << endl;
        return ec.value();
    }

    fmtCtx_.findStreamInfo(ec);
    if (ec) {
        cout << String("获取流信息失败: ", "Failed to get stream info: ") << ec.message() << endl;
        close();
        return ec.value();
    }

    url_ = url;
    opened_ = true;

    for (size_t i = 0; i < fmtCtx_.streamsCount(); i++) {
        av::Stream st = fmtCtx_.stream(i);
        AVMediaType type = st.mediaType();

        if (type == AVMEDIA_TYPE_VIDEO && videoStreamIndex_ < 0) {
            av::CodecParametersView codecpar = st.codecParameters();
            if (codecpar.raw()->width == 0 || codecpar.raw()->height == 0) {
                continue;
            }

            vdec_ = av::VideoDecoderContext(st);
            vdec_.raw()->thread_count = encodeThreads > 0 ? encodeThreads : 2;
            vdec_.raw()->thread_type  = FF_THREAD_FRAME;
            vdec_.open(ec);
            if (ec) {
                LOGD("视频解码器打开失败: %s", ec.message().c_str());
                vdec_ = av::VideoDecoderContext();
                continue;
            }
            videoStreamIndex_ = static_cast<int>(i);

            // 对于图片的基本检查：
            // 1) demuxer 为 image2 / *_pipe 时，一定是单张图片（单文件打开走的就是这两个）
            // 2) nb_frames == 1 是明确的单帧信号
            // 3) codec 白名单兜底（jpg/png/gif/tiff 等），
            //    但必须同时满足"无音频流 + 只有一条流 + 时长为 0/极短"，
            //    否则会把 MJPEG 编码的视频（.avi 里的 mjpeg）误判成图片
            av::Stream vStream = fmtCtx_.stream(videoStreamIndex_);
            AVCodecID id = vStream.codecParameters().codecId();
            int64_t nbFrames = vStream.raw()->nb_frames;

            bool isImageDemuxer = false;
            if (fmtCtx_.raw()->iformat && fmtCtx_.raw()->iformat->name) {
                const char* dn = fmtCtx_.raw()->iformat->name;
                isImageDemuxer = std::strstr(dn, "image2") != nullptr ||
                                 std::strstr(dn, "_pipe") != nullptr;
                LOGD("图片检查: demuxer=%s, codec=%s, nb_frames=%lld",
                     dn, avcodec_get_name(id), (long long)nbFrames);
            }

            bool isImageCodec = id == AV_CODEC_ID_PNG || id == AV_CODEC_ID_MJPEG ||
                                id == AV_CODEC_ID_JPEG2000 || id == AV_CODEC_ID_JPEGLS ||
                                id == AV_CODEC_ID_JPEGXL || id == AV_CODEC_ID_JPEGXL_ANIM ||
                                id == AV_CODEC_ID_JPEGXS || id == AV_CODEC_ID_WEBP ||
                                id == AV_CODEC_ID_BMP || id == AV_CODEC_ID_GIF ||
                                id == AV_CODEC_ID_TIFF;

            double imgDur = fmtCtx_.raw()->duration > 0
                            ? (double)fmtCtx_.raw()->duration / AV_TIME_BASE : 0.0;
            bool singleShortStream = audioStreamIndex_ < 0 &&
                                     fmtCtx_.streamsCount() == 1 && imgDur <= 0.2;

            if ((isImageDemuxer || nbFrames == 1 || (isImageCodec && singleShortStream)) &&
                !vStream.isAttachment()) {
                cout << String("这是一张图片...", "It's a picture...") << endl;
                isPicture_ = true;
            }
        }
        else if (type == AVMEDIA_TYPE_AUDIO && audioStreamIndex_ < 0) {
            adec_ = av::AudioDecoderContext(st);
            adec_.open(ec);
            if (ec) {
                LOGD("音频解码器打开失败: %s", ec.message().c_str());
                adec_ = av::AudioDecoderContext();
                continue;
            }
            audioStreamIndex_ = static_cast<int>(i);
        }
    }

    return 0;
}

// ==========================================
// 辅助：根据编码器支持的采样格式自动挑选输出采样格式
// ==========================================
static AVSampleFormat pickEncoderSampleFormat(const AVCodec *codec) {
    if (!codec) {
        return AV_SAMPLE_FMT_FLTP;
    }

    const enum AVSampleFormat *sampleFmts = nullptr;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    // FFmpeg 7.1+ 的官方接口（sample_fmts 字段已废弃）
    avcodec_get_supported_config(nullptr, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0,
                                 reinterpret_cast<const void**>(&sampleFmts), nullptr);
#else
    sampleFmts = codec->sample_fmts;
#endif

    if (!sampleFmts) {
        return AV_SAMPLE_FMT_FLTP;
    }
    // 优先 FLTP（aac 等常用），否则取第一个支持的格式
    for (int i = 0; sampleFmts[i] != AV_SAMPLE_FMT_NONE; i++) {
        if (sampleFmts[i] == AV_SAMPLE_FMT_FLTP) {
            return AV_SAMPLE_FMT_FLTP;
        }
    }
    return sampleFmts[0];
}

// =======================================
// 额外写入一条元数据到输出文件
// 必须在 openOutput（写文件头）之前调用
// ========================================
void FFmpeg::addMetadata(const AVDictionaryEntry *entry) {
    if (!entry || !entry->key || !entry->value) return;
    if (outFmtCtx_.isOpened()) {
        av_dict_set(&outFmtCtx_.raw()->metadata, entry->key, entry->value, 0);
        LOGI("额外元数据已写入: %s=%s", entry->key, entry->value);
    } else {
        av_dict_set(&pendingMetadata_, entry->key, entry->value, 0);
        LOGI("额外元数据已暂存: %s=%s", entry->key, entry->value);
    }
}

// 同上
void FFmpeg::addMetadata(const char* key, const char* value) {
    if (!key || !value) return;
    if (outFmtCtx_.isOpened()) {
        av_dict_set(&outFmtCtx_.raw()->metadata, key, value, 0);
        LOGI("额外元数据已写入: %s=%s", key, value);
    } else {
        av_dict_set(&pendingMetadata_, key, value, 0);
        LOGI("额外元数据已暂存: %s=%s", key, value);
    }
}

// ============================
// 统一的输出初始化入口：按功能名分派
// 编码器与全部参数均取自 enc_par 命名空间。
// 完成：打开输出 → 创建编码器 → 创建输出流 → 初始化 sws/swr → 写文件头；
// 不执行编码，由调用方随后调用 encodeToFile() 写出。
// ============================
int FFmpeg::openOutput(const std::string& functionName) {
    const std::string &outputPath = enc_par::outputPath;
    if (outputPath.empty()) {
        cout << String("输出路径为空, 取消编码", "Output path is empty, encoding cancelled") << endl;
        cout.flush();
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }
    if (!fmtCtx_.isOpened()) {
        cout << String("未打开输入文件...", "Input file not opened...") << endl;
        LOGD("未打开输出文件...");
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }
    if (!hasVideo() && !hasAudio()) {
        cout << String("未找到音视频流...", "No audio/video stream found...") << endl;
        LOGD("未找到音视频流...");
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }
    if (isPicture_) {
        cout << String("这似乎是一个图片...", "It seems like a picture...");
        LOGD("这似乎是一个图片...");
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }

    // 每次初始化输出前重置纯复制状态，避免上一次"提取音轨"影响后续编码
    streamCopy_ = false;
    streamCopyIndex_ = -1;

    // ---------- 参数准备：按功能名分派，默认沿用源参数 ----------
    AVCodecID videoID = AV_CODEC_ID_NONE;
    AVCodecID audioID = AV_CODEC_ID_NONE;
    int64_t videoBitrate = 0;
    int64_t audioBitrate = 0;
    const char *presetStr = nullptr;
    double targetFps = 0.0;
    int outWidth = 0, outHeight = 0;
    int targetSampleRate = 0;
    bool allowHardware = true;
    bool keepSourceChannelLayout = false;
    bool copySourceMetadata = true;

    callJavaSetProgress(EncodeState::Preparing);

    if (functionName == "EncodeWithOtherEncoders") {
        // 编码器由名称指定：name → codec_id
        if (!enc_par::encoderVideoCodec.empty()) {
            const AVCodec *vCodec =
                    avcodec_find_encoder_by_name(enc_par::encoderVideoCodec.c_str());
            if (!vCodec) {
                cout << String("找不到视频编码器: ", "Video encoder not found: ")
                     << enc_par::encoderVideoCodec << endl;
                cout.flush();
                callJavaSetProgress(EncodeState::Failed);
                return -EINVAL;
            }
            videoID = vCodec->id;
        }
        if (!enc_par::encoderAudioCodec.empty()) {
            const AVCodec *aCodec =
                    avcodec_find_encoder_by_name(enc_par::encoderAudioCodec.c_str());
            if (!aCodec) {
                cout << String("找不到音频编码器: ", "Audio encoder not found: ")
                     << enc_par::encoderAudioCodec << endl;
                cout.flush();
                callJavaSetProgress(EncodeState::Failed);
                return -EINVAL;
            }
            audioID = aCodec->id;
        }
        presetStr = "veryfast";
    } else if (functionName == "EncodeWithRemux") {
        remuxAll_ = true;
        copySourceMetadata = true;
        videoID = AV_CODEC_ID_NONE;
        audioID = AV_CODEC_ID_NONE;
    } else if (functionName == "EncodeWithCompress") {
        // 压缩等级控制 码率/帧率/分辨率/采样率：level=1 最小体积, level=10 原画质
        int presetLevel = enc_par::compressLevel;
        if (presetLevel < 1 || presetLevel > 10)
            throw std::invalid_argument("presetLevel must be 1~10!");

        const double bitrateScale = 0.15 + (presetLevel - 1) * 0.85 / 9.0;
        const double fpsScale = 0.4 + (presetLevel - 1) * 0.6 / 9.0;
        const double scaleFactor = 0.6 + (presetLevel - 1) * 0.4 / 9.0;
        const int sampleRateTable[] = {22050, 24000, 32000, 44100, 48000};
        const int srIdx = (presetLevel - 1) * 4 / 9;  // 0~4
        targetSampleRate = sampleRateTable[srIdx];

        int64_t srcVideoBitrate = 0;
        int64_t srcAudioBitrate = 0;
        int srcWidth = 0, srcHeight = 0;
        int srcSampleRate = 0;
        double srcVideoFps = 25.0;

        if (hasVideo()) {
            AVStream *st = fmtCtx_.raw()->streams[videoStreamIndex_];
            videoID = AV_CODEC_ID_H264;  // 强制 H.264，配合 allowHardware=false 走 libx264 软编
            srcVideoBitrate = st->codecpar->bit_rate;
            if (srcVideoBitrate <= 0) srcVideoBitrate = 2000000;
            srcWidth = st->codecpar->width;
            srcHeight = st->codecpar->height;
            AVRational fr = st->avg_frame_rate;
            if (fr.num > 0 && fr.den > 0) srcVideoFps = av_q2d(fr);
        }
        if (hasAudio()) {
            AVStream *st = fmtCtx_.raw()->streams[audioStreamIndex_];
            audioID = st->codecpar->codec_id;
            srcAudioBitrate = st->codecpar->bit_rate;
            if (srcAudioBitrate <= 0) srcAudioBitrate = 128000;
            srcSampleRate = st->codecpar->sample_rate;
        }

        // 计算输出分辨率（保证偶数）
        if (hasVideo()) {
            outWidth = (int) (srcWidth * scaleFactor / 2) * 2;
            outHeight = (int) (srcHeight * scaleFactor / 2) * 2;
            if (outWidth < 16) outWidth = 16;
            if (outHeight < 16) outHeight = 16;
        }

        // 计算目标帧率（最低 15fps，不超过源帧率）
        targetFps = srcVideoFps * fpsScale;
        if (targetFps < 15.0) targetFps = 15.0;
        if (targetFps > srcVideoFps) targetFps = srcVideoFps;

        // 码率按等级缩放，音频再叠加采样率比例
        videoBitrate = (int64_t)(srcVideoBitrate * bitrateScale);
        audioBitrate = (int64_t)(srcAudioBitrate * bitrateScale);
        if (hasAudio() && srcSampleRate > 0 && targetSampleRate < srcSampleRate) {
            audioBitrate = (int64_t)(audioBitrate * (double) targetSampleRate / srcSampleRate);
        }

        // x264/x265/vp9 支持 preset 私有选项
        bool codecSupportPreset = false;
        if (hasVideo() && (videoID == AV_CODEC_ID_H264 || videoID == AV_CODEC_ID_HEVC ||
                           videoID == AV_CODEC_ID_VP9)) {
            codecSupportPreset = true;
        }
        presetStr = codecSupportPreset ? "veryfast" : nullptr;

        // 压缩强制软件编码，避免硬件编码画质差
        allowHardware = false;
        keepSourceChannelLayout = false;

        cout << String("===== 开始压缩 =====", "===== Start compressing =====") << endl;
        cout << String("输出: ", "Output: ") << outputPath << endl;
        cout << String("压缩等级: ", "Compression level: ") << presetLevel << endl;
        cout << String("  码率缩放: ", "  Bitrate scale: ") << bitrateScale << endl;
        cout << String("  帧率缩放: ", "  Frame rate scale: ") << fpsScale << " (" << targetFps << " fps)"
             << endl;
        cout << String("  分辨率缩放: ", "  Resolution scale: ") << scaleFactor << endl;
        if (hasVideo()) {
            cout << String("输出分辨率: ", "Output resolution: ") << outWidth << "x" << outHeight
                 << endl;
            cout << String("视频码率: ", "Video bitrate: ") << (videoBitrate / 1000) << " kbps"
                 << endl;
        }
        if (hasAudio()) {
            cout << String("输出采样率: ", "Output sample rate: ") << targetSampleRate << " Hz"
                 << endl;
            cout << String("音频码率: ", "Audio bitrate: ") << (audioBitrate / 1000) << " kbps"
                 << endl;
        }
        cout.flush();


    } else if (functionName == "EncodeWithExtraAudio") {
        if (!hasVideo()) {
            cout << String("缺少视频流...", "Video stream is missing...") << endl;
            LOGD("缺少视频流...");
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }

        if (!enc_par::audioPath || enc_par::audioPath[0] == '\0') {
            cout << String("音频路径为空...", "Audio path is empty...") << endl;
            LOGD("音频路径为空...");
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }

        std::error_code ec;
        extraFmtCtx_.openInput(enc_par::audioPath, ec);
        if (ec) {
            cout << String("无法打开音频文件...", "Unable to open audio file...") << endl;
            LOGD("无法打开音频文件...");
            callJavaSetProgress(EncodeState::Failed);
            return ec.value();
        }

        extraFmtCtx_.findStreamInfo(ec);
        if (ec) {
            cout << String("无法查找流信息...", "Unable to retrieve stream info...");
            LOGD("无法查找流信息...");
            callJavaSetProgress(EncodeState::Failed);
            return ec.value();
        }

        extraAudioStreamIndex_ = -1;
        for (int i = 0; i < extraFmtCtx_.streamsCount(); i++) {
            if (extraFmtCtx_.stream(i).isAudio()) { extraAudioStreamIndex_ = i; break; }
        }

        if (extraAudioStreamIndex_ < 0) {
            cout << String("无法找到音频流...", "Unable to find audio stream...");
            LOGD("无法找到音频流...");
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }

        // 取外部音频文件里已找到的音频流（不能在输入上下文上 addStream：
        // 那会新建一个空的 codecpar，导致 audioID=NONE / 采样率=0，并在读上下文里引发崩溃）
        av::Stream aStream = extraFmtCtx_.stream(extraAudioStreamIndex_);

        extraAdec_ = av::AudioDecoderContext(aStream);
        extraAdec_.open(ec);
        if (ec) {
            cout << String("外部音频解码器打开失败...", "Failed to open external audio decoder...") << endl;
            LOGD("外部音频解码器打开失败...");
            callJavaSetProgress(EncodeState::Failed);
            return ec.value();
        }

        useExtraAudio_ = true;

        AVStream *vStream = fmtCtx_.raw()->streams[videoStreamIndex_];
        videoID = vStream->codecpar->codec_id;
        videoBitrate = vStream->codecpar->bit_rate;

        AVCodecParameters *codecpar = aStream.codecParameters().raw();
        audioID = codecpar->codec_id;
        audioBitrate = codecpar->bit_rate;
        targetSampleRate = codecpar->sample_rate;
        keepSourceChannelLayout = true;
        copySourceMetadata = true;
        presetStr = "veryfast";
    } else if (functionName == "EncodeWithExtractAudio") {
        // 纯复制（remux）：把源音频流原样搬进新容器，不建编码器
        if (!hasAudio()) {
            cout << String("缺少音频流...", "Audio stream is missing...") << endl;
            LOGD("缺少音频流...");
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }
        streamCopy_ = true;
        streamCopyIndex_ = audioStreamIndex_;
        audioID = AV_CODEC_ID_NONE;   // 置空后 wantAudio 为 false，跳过编码器初始化
        videoID = AV_CODEC_ID_NONE;
        copySourceMetadata = true;    // 保留源音频的 tag（mp3/flac 等）
        presetStr = "veryfast";

        
    } else if (functionName == "EncodeWithTrim" ||
               functionName == "EncodeWithBrightness" ||
               functionName == "EncodeWithMetadata") {
        // 截取/亮度/元数据：复用源编码器与全部源参数
        if (hasVideo()) {
            AVStream* st = fmtCtx_.raw()->streams[videoStreamIndex_];
            videoID = st->codecpar->codec_id;
            videoBitrate = st->codecpar->bit_rate;
        }
        if (hasAudio()) {
            AVStream* st = fmtCtx_.raw()->streams[audioStreamIndex_];
            audioID = st->codecpar->codec_id;
            audioBitrate = st->codecpar->bit_rate;
        }

        // 容器兼容性检查 + 自动降级：输出容器不支持源编码器时，自动选择容器支持的默认编码器
        const AVOutputFormat *ofmt = av_guess_format(nullptr, outputPath.c_str(), nullptr);
        if (ofmt) {
            if (hasVideo() && avformat_query_codec(ofmt, videoID, FF_COMPLIANCE_NORMAL) == 0) {
                cout << String("容器不支持视频编码器 ", "Container does not support video encoder ")
                     << avcodec_get_name(videoID)
                     << String("，自动降级为 libx264", ", falling back to libx264") << endl;
                LOGD("容器不支持视频编码器 %s, 自动降级为 libx264", avcodec_get_name(videoID));
                videoID = AV_CODEC_ID_H264;
                videoBitrate = 0;  // 降级后用编码器默认码率
            }
            if (hasAudio() && avformat_query_codec(ofmt, audioID, FF_COMPLIANCE_NORMAL) == 0) {
                // 根据容器选择兼容的默认音频编码器
                AVCodecID fallbackAudioID = AV_CODEC_ID_MP3;  // 默认 libmp3lame，兼容性最好
                const char *ofmtName = ofmt->name;
                if (strcmp(ofmtName, "wav") == 0) {
                    fallbackAudioID = AV_CODEC_ID_PCM_S16LE;
                } else if (strcmp(ofmtName, "mp3") == 0) {
                    fallbackAudioID = AV_CODEC_ID_MP3;
                } else if (strcmp(ofmtName, "mp4") == 0 || strcmp(ofmtName, "mov") == 0 ||
                           strcmp(ofmtName, "m4a") == 0 || strcmp(ofmtName, "aac") == 0) {
                    fallbackAudioID = AV_CODEC_ID_AAC;
                } else if (strcmp(ofmtName, "ogg") == 0 || strcmp(ofmtName, "oga") == 0) {
                    fallbackAudioID = AV_CODEC_ID_VORBIS;
                }
                // 确认降级后的编码器确实被容器支持
                if (avformat_query_codec(ofmt, fallbackAudioID, FF_COMPLIANCE_NORMAL) == 0) {
                    fallbackAudioID = AV_CODEC_ID_MP3;  // 兜底再试 MP3
                }
                cout << String("容器不支持音频编码器 ", "Container does not support audio encoder ")
                     << avcodec_get_name(audioID)
                     << String("，自动降级为 ", ", falling back to ")
                     << avcodec_get_name(fallbackAudioID) << endl;
                LOGD("容器不支持音频编码器 %s, 自动降级为 %s",
                     avcodec_get_name(audioID), avcodec_get_name(fallbackAudioID));
                audioID = fallbackAudioID;
                audioBitrate = 0;  // 降级后用编码器默认码率
            }
        }

        cout << String("===== 直接转码（沿用源参数） =====", "===== Direct transcode (reusing source parameters) =====") << endl;
        cout << String("输出: ", "Output: ") << outputPath << endl;
        if (hasVideo()) {
            cout << String("视频编码器: ", "Video encoder: ") << avcodec_get_name(videoID)
                 << "  " << vdec_.width() << "x" << vdec_.height() << endl;
            if (videoBitrate > 0)
                cout << String("视频码率: ", "Video bitrate: ") << (videoBitrate / 1000) << " kbps" << endl;
        }
        if (hasAudio()) {
            cout << String("音频编码器: ", "Audio encoder: ") << avcodec_get_name(audioID)
                 << "  " << adec_.sampleRate() << " Hz" << endl;
            if (audioBitrate > 0)
                cout << String("音频码率: ", "Audio bitrate: ") << (audioBitrate / 1000) << " kbps" << endl;
        }
        cout.flush();

        // 沿用源分辨率/帧率/采样率/声道布局；编码线程数仍由 encodeThreads 控制
        keepSourceChannelLayout = true;
        // 元数据功能不复制源元数据，只写入用户填写的字段
        copySourceMetadata = (functionName != "EncodeWithMetadata");
    } else {
        cout << String("未知的输出初始化功能: ", "Unknown output initialization function: ")
             << functionName << endl;
        cout.flush();
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }

    outPath_ = outputPath;

    // ---------- 通用输出初始化（原 initOutputContext 主体） ----------
    bool wantVideo = hasVideo() && videoID != AV_CODEC_ID_NONE;
    bool wantAudio = (hasAudio() || useExtraAudio_) && audioID != AV_CODEC_ID_NONE;

    // 根据输出路径扩展名猜测封装格式，并检查容器兼容性
    const AVOutputFormat *ofmt = av_guess_format(nullptr, outPath_.c_str(), nullptr);
    if (!ofmt) {
        cout << String("无法根据扩展名识别输出格式: ", "Unable to detect output format from extension: ")
             << outPath_ << endl;
        LOGD("无法根据扩展名识别输出格式: %s", outPath_.c_str());
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }
    if (wantVideo && avformat_query_codec(ofmt, videoID, FF_COMPLIANCE_NORMAL) == 0) {
        cout << String("容器不支持视频编码器: ", "Container does not support video encoder: ")
             << avcodec_get_name(videoID);
        cout << String("，已跳过视频流", ", video stream skipped") << endl;
        LOGD("容器不支持视频编码器: %s, 已跳过视频流", avcodec_get_name(videoID));
        wantVideo = false;
    }
    if (wantAudio && avformat_query_codec(ofmt, audioID, FF_COMPLIANCE_NORMAL) == 0) {
        cout << String("容器不支持音频编码器 ", "Container does not support audio encoder ")
             << avcodec_get_name(audioID);
        cout << String("，已跳过音频流", ", audio stream skipped") << endl;
        LOGD("容器不支持音频编码器: %s, 已跳过音频流", avcodec_get_name(audioID));
        wantAudio = false;
    }
    if (!streamCopy_ && !remuxAll_ && !wantVideo && !wantAudio) {
        cout << String("没有可编码的音视频流...", "No audio/video stream available for encoding...") << endl;
        LOGD("没有可编码的音视频流...");
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    } else if (remuxAll_) {
        // 此处 outFmtCtx_ 还没 openOutput，outputFormat() 为空，必须用上面按扩展名猜到的 ofmt
        const av::OutputFormat oFmt(ofmt);
        const bool wantAudioOnly = oFmt.defaultAudioCodecId() == AV_CODEC_ID_NONE;

        // AVI 不支持现代编码的 B 帧重排序，写包阶段会被 muxer 拒绝，这里提前拦截
        if (std::string(oFmt.name()) == "avi") {
            for (uint8_t i = 0; i < fmtCtx_.streamsCount(); i++) {
                const AVCodecID id = fmtCtx_.stream(i).raw()->codecpar->codec_id;
                if (id == AV_CODEC_ID_H264 || id == AV_CODEC_ID_HEVC ||
                    id == AV_CODEC_ID_AV1 || id == AV_CODEC_ID_VP9) {
                    cout << String("AVI 不支持该视频编码, 请改选 MKV 或 MP4",
                                   "AVI does not support this video codec, please use MKV or MP4") << endl;
                    callJavaSetProgress(EncodeState::Failed);
                    return -EINVAL;
                }
            }
        }

        LOGI("RemuxAll: 开始复制编码器信息和流索引");
        for (uint8_t i = 0; i < fmtCtx_.streamsCount(); i++) {
            av::Stream stream = fmtCtx_.stream(i);
            av::CodecParametersView par = stream.codecParameters();

            if (!stream.isAudio() && !stream.isVideo()) continue;
            if (stream.isAttachment()) continue;
            if (wantAudioOnly && stream.isVideo()) continue;

            if (avformat_query_codec(oFmt.raw(), par.codecId(), FF_COMPLIANCE_NORMAL) == 0) {
                cout << String("编码器", "Encoder ") << avcodec_get_name(par.codecId())
                     << String("不被", " is not supported by container") << oFmt.longName() << endl
                     << String("编码失败...", "encode failed") << endl;
                cout << String("* 可以使用MKV/MKA万能容器来封装", "* You can use MKV/MKA container to contain") << endl;
                callJavaSetProgress(EncodeState::Failed);
                return -EINVAL;
            }

            av::Stream oStream = outFmtCtx_.addStream();
            if (!oStream.isValid()) {
                cout << String("创建输出流失败...", "Can not create outputStream") << endl;
                return -ENOMEM;
            }
            // 复制编码器信息
            oStream.codecParameters().copyFrom(par);
            oStream.codecParameters().codecTag(0);
            oStream.setTimeBase(stream.timeBase());
            oStream.raw()->disposition = stream.raw()->disposition;

            // 流的索引
            const uint8_t idx = outFmtCtx_.streamsCount() - 1;
            streamCopyMap_.emplace_back(i, idx);
            if (stream.isVideo()) outVStream_ = oStream;
            if (stream.isAudio()) outAStream_ = oStream;
        }
        if (streamCopyMap_.empty()) {
            cout << String("没有可以复制的流...", "Not stream can be copied") << endl;
            LOGD("没有可以复制的流...");
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }

        cout << String("输出容器: ", "Output container: ") << oFmt.name()
             << String("，流数: ", ", streams: ") << outFmtCtx_.raw()->nb_streams << endl;
        for (unsigned k = 0; k < outFmtCtx_.raw()->nb_streams; ++k) {
            AVStream* st = outFmtCtx_.raw()->streams[k];
            cout << String("输出流 ", "Output stream ") << k
                 << String(": 编码=", ": codec=") << avcodec_get_name(st->codecpar->codec_id)
                 << String(" 类型=", " type=") << (int)st->codecpar->codec_type
                 << String(" tb=", " tb=") << st->time_base.num << "/" << st->time_base.den
                 << String(" tag=", " tag=") << st->codecpar->codec_tag
                 << String(" extradata=", " extradata=") << st->codecpar->extradata_size << endl;
        }
    }

    std::error_code ec;

    LOGI("打开输出文件");
    // 打开输出（只调用一次）
    outFmtCtx_.openOutput(outPath_, ec);
    if (ec) {
        cout << String("打开输出文件失败...", "Failed to open output file...") << endl;
        LOGD("打开输出文件失败...");
        callJavaSetProgress(EncodeState::Failed);
        return ec.value();
    }

    // ========== 纯复制（提取音轨）：建输出流并复制源音频参数 ==========
    if (streamCopy_) {
        AVStream* inSt = fmtCtx_.raw()->streams[streamCopyIndex_];
        AVCodecParameters* srcPar = inSt->codecpar;

        // 容器与源编码兼容性检查（如 AAC 不能直接写入 .mp3）
        if (avformat_query_codec(outFmtCtx_.raw()->oformat, srcPar->codec_id,
                                 FF_COMPLIANCE_NORMAL) == 0) {
            cout << String("输出容器不支持该音频编码: ", "Output container does not support this audio codec: ")
                 << avcodec_get_name(srcPar->codec_id)
                 << String("，请更换输出扩展名", ", please change the output extension") << endl;
            LOGD("输出容器不支持音频编码器: %s", avcodec_get_name(srcPar->codec_id));
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }

        av::Stream outStream = outFmtCtx_.addStream();
        if (!outStream.isValid()) {
            cout << String("创建输出音频流失败", "Failed to create output audio stream") << endl;
            callJavaSetProgress(EncodeState::Failed);
            return -ENOMEM;
        }

        avcodec_parameters_copy(outStream.raw()->codecpar, srcPar);  // extradata/采样率/声道全部继承
        outStream.raw()->codecpar->codec_tag = 0;                    // 交给 muxer 选择 tag
        outStream.raw()->time_base = inSt->time_base;
        outAStream_ = outStream;

        cout << String("提取音频: ", "Extracting audio: ") << avcodec_get_name(srcPar->codec_id)
             << " " << srcPar->sample_rate << " Hz" << endl;
        LOGI("提取音频: codec=%s, %d Hz, %d ch",
             avcodec_get_name(srcPar->codec_id), srcPar->sample_rate,
             srcPar->ch_layout.nb_channels);
        cout.flush();
    }

    const bool needGlobalHeader = !!(outFmtCtx_.raw()->oformat->flags & AVFMT_GLOBALHEADER);

    // ========== 视频初始化 ==========
    if (wantVideo) {
        // 尝试启用Android硬件编码（allowHardware=false 时强制软件编码）
        const AVCodec* hwCodec = nullptr;
        if (allowHardware) {
            if (videoID == AV_CODEC_ID_H264) hwCodec = avcodec_find_encoder_by_name("h264_mediacodec");
            else if (videoID == AV_CODEC_ID_HEVC) hwCodec = avcodec_find_encoder_by_name("hevc_mediacodec");
        }

        av::Codec vCodec = hwCodec ? av::Codec(hwCodec) : av::findEncodingCodec(videoID);
        const bool isHardWare = (hwCodec != nullptr);
        if (vCodec.isNull()) {
            cout << String("找不到视频编码器: ", "Video encoder not found: ") << videoID << endl;
            LOGD("找不到视频编码器: %s", avcodec_get_name(videoID));
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }

        venc_ = av::VideoEncoderContext(vCodec);

        int srcWidth = vdec_.width() & ~1;
        int srcHeight = vdec_.height() & ~1;
        if (outWidth <= 0) outWidth = srcWidth;
        if (outHeight <= 0) outHeight = srcHeight;
        outWidth &= ~1;
        outHeight &= ~1;
        venc_.raw()->width = outWidth;
        venc_.raw()->height = outHeight;
        // 编码器输入格式必须与 sws 输出/yuvFrame 一致（都是 YUV420P）。
        // 不能用 vdec_.pixelFormat()：硬件解码输出 NV12、10bit 源输出 P010/YUV420P10
        // 时，编码器按错误格式解释 UV 平面会导致颜色糊在一起花屏。
        const AVPixelFormat *supportedPixelFmts = venc_.raw()->codec->pix_fmts;
        if (supportedPixelFmts) {
            // 使用于源文件最相似的
            venc_.raw()->pix_fmt = avcodec_find_best_pix_fmt_of_list(
                    supportedPixelFmts, vdec_.pixelFormat(), 0, nullptr
            );
            if (venc_.raw()->pix_fmt == AV_PIX_FMT_NONE)  {venc_.raw()->pix_fmt = supportedPixelFmts[0]; }
        } else {
            // 兜底用
            venc_.raw()->pix_fmt = AV_PIX_FMT_YUV420P;
        }

        AVRational inFrameRate = fmtCtx_.raw()->streams[videoStreamIndex_]->avg_frame_rate;
        if (inFrameRate.den <= 0 || inFrameRate.num <= 0) {
            inFrameRate = {25, 1};
        }
        // 外部指定目标帧率则覆盖
        if (targetFps > 1.0) {
            AVRational target = av_d2q(targetFps, 1000);
            inFrameRate = target;
        }
        // 启用多线程编码(软解)
        if (!isHardWare) {
            LOGD("使用软件编码");
            int threads = encodeThreads > 0 ? encodeThreads : 2;
            if (videoID == AV_CODEC_ID_MPEG4) {
                // mpeg4 不支持 frame 级多线程，但支持 slice 级
                venc_.raw()->thread_count = threads;
                venc_.raw()->thread_type  = FF_THREAD_SLICE;
            } else {
                venc_.raw()->thread_count = threads;
                venc_.raw()->thread_type  = FF_THREAD_FRAME;
            }
        } else {
            cout << String("启用H264/H265硬编码", "Enabling H264/H265 hardware encoding");
            LOGD("启用H264/H265硬编码");
            venc_.raw()->thread_count = encodeThreads > 0 ? encodeThreads : 2;
            if (venc_.raw()->priv_data) {
                av_opt_set(venc_.raw()->priv_data, "bitrate-mode", "VBR", 0);
            }
        }

        // 帧率四舍五入到整数，mpeg4 对非整数帧率支持不好
        int fpsInt = (int)(av_q2d(inFrameRate) + 0.5);
        if (fpsInt < 1) fpsInt = 25;
        AVRational encFrameRate = {fpsInt, 1};
        venc_.raw()->framerate = encFrameRate;
        venc_.raw()->time_base = av_inv_q(encFrameRate);
        venc_.raw()->gop_size = 25;
        venc_.raw()->max_b_frames = 0;
        venc_.raw()->qmax = 30;
        venc_.raw()->qmin = 2;

        // 码率与 preset 设置
        // 默认 preset 用 veryfast（重编码提速约 50%，画质损失可接受）
        const char *effectivePreset = (presetStr && presetStr[0]) ? presetStr : "veryfast";
        if (videoBitrate > 0) {
            venc_.raw()->bit_rate = videoBitrate;
            // 外部传入 bitrate 时优先使用 ABR，不使用 CRF
            venc_.setOption("preset", effectivePreset);
        } else if (videoID == AV_CODEC_ID_H264 || videoID == AV_CODEC_ID_HEVC) {
            // 未传 bitrate 时回退到默认 preset+crf
            venc_.setOption("preset", effectivePreset);
            venc_.setOption("tune", "zerolatency");
            venc_.setOption("crf", "27");
        } else {
            venc_.raw()->bit_rate = 2000000;
        }

        // mpeg4 等编码器需要 GLOBAL_HEADER
        venc_.raw()->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

        // libx264 专用提速参数（重编码场景，画质优先让位于速度）
        // 仅对 libx264 有效，硬编/其他编码器忽略
        if (!isHardWare && vCodec.name() == "libx264") {
            av_opt_set(venc_.raw()->priv_data, "subme", "2", 0);        // 默认7, 降到2提速明显
            av_opt_set(venc_.raw()->priv_data, "refs", "1", 0);          // 默认3, 降到1
            av_opt_set(venc_.raw()->priv_data, "rc-lookahead", "10", 0); // 默认40, 降到10
            av_opt_set(venc_.raw()->priv_data, "aq-mode", "0", 0);        // 默认1, 关闭自适应量化
            av_opt_set(venc_.raw()->priv_data, "scenecut", "0", 0);       // 关闭场景切换检测(减少I帧波动)
            LOGD("libx264 提速参数: subme=2 refs=1 rc-lookahead=10 aq-mode=0 scenecut=0");
        }

        int openRet = avcodec_open2(venc_.raw(), vCodec.raw(), nullptr);
        LOGD("venc after open: %dx%d pix=%d tb=%d/%d fr=%d/%d br=%ld gop=%d flags=0x%x openRet=%d",
             venc_.width(), venc_.height(), static_cast<int>(venc_.pixelFormat().get()),
             venc_.raw()->time_base.num, venc_.raw()->time_base.den,
             venc_.raw()->framerate.num, venc_.raw()->framerate.den,
             venc_.bitRate(), venc_.gopSize(), venc_.raw()->flags, openRet);

        if (openRet < 0) {
            char errbuf[256] = {0};
            av_strerror(openRet, errbuf, sizeof(errbuf));
            cout << String("打开视频编码器失败: ", "Failed to open video encoder: ") << errbuf << endl;
            LOGD("打开视频编码器%s失败: ret=%d, %s", avcodec_get_name(videoID), openRet, errbuf);
            callJavaSetProgress(EncodeState::Failed);
            return openRet;
        }

        outVStream_ = outFmtCtx_.addStream(venc_, ec);
        if (ec) {
            cout << String("创建输出视频流失败: ", "Failed to create output video stream: ")
                 << ec.message() << endl;
            LOGD("创建输出视频流失败: %s", ec.message().c_str());
            callJavaSetProgress(EncodeState::Failed);
            return ec.value();
        }
        // 显式将输出流的 time_base 与编码器对齐：avformat_new_stream 只给出默认值，
        // 若其 num 非 0，muxer 的 init_muxer 不会再用 sample_rate 推导 time_base，
        // 导致写入时把编码器时基(如 1/48000)的 pts 错误换算，Ogg 的 granule 失真 -> 播放加速。
        outVStream_.raw()->time_base = venc_.raw()->time_base;

        cout << String("视频编码器: ", "Video encoder: ") << avcodec_get_name(videoID)
             << " (" << outWidth << "x" << outHeight << ")" << endl;
    }

    // ========== 音频初始化 ==========
    if (wantAudio) {
        av::Codec aCodec = av::findEncodingCodec(audioID);
        if (aCodec.isNull()) {
            cout << String("找不到音频编码器, 已取消音频...", "Audio encoder not found, audio cancelled...") << endl;
            LOGD("找不到音频编码器%s, 已取消音频...", avcodec_get_name(aCodec.id()));
        } else {
            aenc_ = av::AudioEncoderContext(aCodec);

            AVSampleFormat outSampleFmt = pickEncoderSampleFormat(aCodec.raw());
            int outSampleRate = (targetSampleRate > 0) ? targetSampleRate : activeAudioDecoder().sampleRate();
            // Opus 只支持 8/12/16/24/48 kHz。若仍按源采样率(常见 44.1kHz)交给编码器，
            // 编码器会按 48kHz 处理，而重采样器仍输出源采样率，时间戳推进过快 → 播放加速。
            if (audioID == AV_CODEC_ID_OPUS &&
                outSampleRate != 8000 && outSampleRate != 12000 && outSampleRate != 16000 &&
                outSampleRate != 24000 && outSampleRate != 48000) {
                outSampleRate = (outSampleRate >= 36000) ? 48000 :
                                (outSampleRate >= 20000) ? 24000 :
                                (outSampleRate >= 14000) ? 16000 :
                                (outSampleRate >= 10000) ? 12000 : 8000;
                LOGD("Opus 不支持源采样率，已重采样为 %d Hz", outSampleRate);
            }
            aenc_.setSampleRate(outSampleRate);
            aenc_.setSampleFormat(outSampleFmt);
            aenc_.setBitRate(audioBitrate > 0 ? audioBitrate : 128 * 1000);
            aenc_.setTimeBase(av::Rational(1, outSampleRate));

            if (keepSourceChannelLayout) {
                // 沿用源声道布局（单声道/立体声/5.1 等保持不变）
                av_channel_layout_copy(&aenc_.raw()->ch_layout, &activeAudioDecoder().raw()->ch_layout);
            } else {
                AVChannelLayout stereoLayout = AV_CHANNEL_LAYOUT_STEREO;
                av_channel_layout_copy(&aenc_.raw()->ch_layout, &stereoLayout);
            }

            if (needGlobalHeader) {
                aenc_.raw()->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
            }

            // 音频编码提速：libmp3lame/FLAC 调低压缩级别（0=最快, 默认5）
            if (!std::strcmp(aCodec.name(), "libmp3lame") || !std::strcmp(aCodec.name(), "flac")) {
                av_opt_set_int(aenc_.raw()->priv_data, "compression_level", 2, 0);
                LOGD("音频编码器 %s 压缩级别设为 2(提速)", aCodec.name());
            }

            // FFmpeg 内置的 opus/vorbis 原生编码器被标记为 experimental（本工程未编译 libopus/libvorbis），
            // 未开启严格合规时 avcodec_open2 会直接报 "Experimental feature" 并打开失败，
            // 导致 ogg 输出没有任何音频流，随后写入文件头时报 "Invalid argument"。
            if (aCodec.raw()->capabilities & AV_CODEC_CAP_EXPERIMENTAL) {
                aenc_.raw()->strict_std_compliance = FF_COMPLIANCE_EXPERIMENTAL;
                LOGD("音频编码器 %s 为实验性编码器，已启用 experimental 合规", aCodec.name());
            }

            aenc_.open(ec);
            if (ec) {
                cout << String("打开音频编码器失败: ", "Failed to open audio encoder: ")
                     << ec.message() << endl;
                LOGD("打开音频编码器%s失败: %s", avcodec_get_name(aCodec.id()), ec.message().c_str());
                aenc_ = av::AudioEncoderContext();
            } else {
                // FFmpeg 8.x 的原生 opus 编码器把 avctx->frame_size 设为由 opus_delay 推导出的块大小
                // （默认 360ms → 960 样本），但其心理声学模块(enc_psy)仍按 2.5ms(=120 样本)的步长硬编码推进：
                // 每产出 1 个包只回退 steps_out=块大小/120=8 步，且每包只从队列取走 1 个块(960 样本)。
                // 若按上报的 frame_size=960 喂 960 样本帧，则每 8 次调用才出 1 包，输入(8×960)远大于
                // 输出(960)，导致约 8× 丢帧 → ogg 播放加速、内部 bufqueue 溢出丢帧、尾部冲刷极慢(进度卡 99%)。
                // 修复：把 opus 的 frame_size 对齐到 2.5ms 步长(48kHz→120)，按 120 样本/帧喂入，
                // 使“8 次调用 × 120 样本 = 960 样本 = 每包 960 样本”收支平衡（即 FFmpeg ≤7.1 的原始约定）。
                if (aCodec.id() == AV_CODEC_ID_OPUS) {
                    int psyStep = aenc_.raw()->sample_rate > 0 ? aenc_.raw()->sample_rate / 400 : 120;
                    if (psyStep > 0 && aenc_.raw()->frame_size != psyStep) {
                        aenc_.raw()->frame_size = psyStep;
                    }
                }
                // Opus 原生编码器可能不设置 initial_padding(pre-skip)，
                // 导致 ogg muxer 计算 granulepos 错误，播放时音频加速/空白。
                // 标准 Opus 48kHz pre-skip 为 312 样本(6.5ms)。
                if (aCodec.id() == AV_CODEC_ID_OPUS && aenc_.raw()->initial_padding == 0) {
                    aenc_.raw()->initial_padding = 312;
                }
                outAStream_ = outFmtCtx_.addStream(aenc_, ec);
                // 关键：把输出音频流的 time_base 显式设为编码器时基(Opus 为 1/48000)。
                // Ogg muxer 用流 time_base 把 pkt->pts 换算成 granule；若二者不一致，
                // 时间戳会被错误换算，播放时音频加速。
                if (outAStream_.isValid()) {
                    outAStream_.raw()->time_base = aenc_.raw()->time_base;
                }
                // 复制 bit_rate 到 codecpar
                if (outAStream_.isValid()) {
                    outAStream_.raw()->codecpar->bit_rate = aenc_.raw()->bit_rate;
                }
                // 关键：手动确保 initial_padding（Opus pre-skip）和 extradata（OpusHead）
                // 复制到 codecpar。ogg muxer 用 initial_padding 算 granulepos，用 extradata
                // 识别 opus 流。avcpp addStream 可能没复制全，这里手动补一次。
                if (outAStream_.isValid()) {
                    outAStream_.raw()->codecpar->initial_padding = aenc_.raw()->initial_padding;
                    if (aenc_.raw()->extradata && aenc_.raw()->extradata_size > 0) {
                        av_free(outAStream_.raw()->codecpar->extradata);
                        outAStream_.raw()->codecpar->extradata = (uint8_t*) av_mallocz(aenc_.raw()->extradata_size + AV_INPUT_BUFFER_PADDING_SIZE);
                        memcpy(outAStream_.raw()->codecpar->extradata, aenc_.raw()->extradata, aenc_.raw()->extradata_size);
                        outAStream_.raw()->codecpar->extradata_size = aenc_.raw()->extradata_size;
                    }
                }
                if (ec) {
                    cout << String("创建输出音频流失败: ", "Failed to create output audio stream: ") << ec.message() << endl;
                    LOGD("创建输出音频流失败: %s", ec.message().c_str());
                    aenc_ = av::AudioEncoderContext();
                } else {
                    AVChannelLayout outLayout;
                    if (keepSourceChannelLayout) {
                        av_channel_layout_copy(&outLayout, &activeAudioDecoder().raw()->ch_layout);
                    } else {
                        outLayout = AV_CHANNEL_LAYOUT_STEREO;
                    }
                    AVChannelLayout inLayout = {};
                    av_channel_layout_copy(&inLayout, &activeAudioDecoder().raw()->ch_layout);

                    int swrRet = swr_alloc_set_opts2(&swrCtx_,
                                                     &outLayout, outSampleFmt, outSampleRate,
                                                     &inLayout, activeAudioDecoder().sampleFormat(),
                                                     activeAudioDecoder().sampleRate(), 0, nullptr
                    );
                    av_channel_layout_uninit(&inLayout);
                    if (keepSourceChannelLayout) av_channel_layout_uninit(&outLayout);
                    if (swrCtx_ && swrRet >= 0) {
                        swrRet = swr_init(swrCtx_);
                        if (swrRet < 0) {
                            cout << String("初始化重采样失败...", "Failed to initialize resampler...") << endl;
                            LOGD("初始化重采样失败...");
                            swr_free(&swrCtx_);
                            swrCtx_ = nullptr;
                        }
                    }
                    cout << String("音频编码器: ", "Audio encoder: ") << avcodec_get_name(audioID) << endl;
                    LOGI("音频编码器: %s", avcodec_get_name(audioID));
                }
            }
        }
    }

    // 自动避免负时间戳：MP3 编码器有编码延迟(约 1105 样本)，导致第一个音频包 dts 为负，
    // AVI muxer 对负/重复 dts 会报 "non monotonically increasing dts" 而写包失败。
    // av_interleaved_write_frame 会按此选项把所有流包时间戳整体偏移，使最小 dts >= 0。
    outFmtCtx_.raw()->avoid_negative_ts = AVFMT_AVOID_NEG_TS_MAKE_ZERO;

    {
        // 读取配置文件第3行 comment 键值对，写入输出文件 metadata
        // 空值不写入（av_dict_set 传 nullptr 会删除已有条目，空字符串则会写入空值）
        std::ifstream cfg("/data/user/0/com.kgmdecoder.app/files/config.dat");
        if (cfg.is_open()) {
            std::string line;
            std::getline(cfg, line); // 第1行：experimentalFunction
            std::getline(cfg, line); // 第2行：encodeThreads
            std::getline(cfg, line); // 第3行：comment
            if (!line.empty()) {
                av_dict_set(&outFmtCtx_.raw()->metadata, "comment", line.c_str(), 0);
            }
        }

        LOGI("复制1");
        if (copySourceMetadata) {
            // 读取源文件的元数据（容器级别）
            const AVDictionary *dict  = fmtCtx_.raw()->metadata;
            const AVDictionaryEntry *entry = nullptr;
            int srcMetaCount = 0;
            while ((entry = av_dict_iterate(dict, entry))) {
                if (entry && entry->value) {
                    av_dict_set(&outFmtCtx_.raw()->metadata, entry->key, entry->value, 0);
                    srcMetaCount++;
                }
            }
            // 同时复制视频流和音频流的元数据（某些格式如 MP3/ID3 元数据在流级别）
            LOGI("复制");
            if (videoStreamIndex_ >= 0 && videoStreamIndex_ < fmtCtx_.raw()->nb_streams) {
                const AVDictionary *vDict = fmtCtx_.raw()->streams[videoStreamIndex_]->metadata;
                entry = nullptr;
                while ((entry = av_dict_iterate(vDict, entry))) {
                    if (entry && entry->value) {
                        av_dict_set(&outFmtCtx_.raw()->metadata, entry->key, entry->value, 0);
                        srcMetaCount++;
                    }
                }
            }
            if (audioStreamIndex_ >= 0 && audioStreamIndex_ < fmtCtx_.raw()->nb_streams) {
                const AVDictionary *aDict = fmtCtx_.raw()->streams[audioStreamIndex_]->metadata;
                entry = nullptr;
                while ((entry = av_dict_iterate(aDict, entry))) {
                    if (entry && entry->value) {
                        av_dict_set(&outFmtCtx_.raw()->metadata, entry->key, entry->value, 0);
                        srcMetaCount++;
                    }
                }
            }

            // 复制封面（纯音频文件）
            coverStreamIndex_ = -1;
            if (hasAudio() && !hasVideo()) {
                for (size_t i = 0; i < fmtCtx_.streamsCount(); i++) {
                    av::Stream inStream = fmtCtx_.stream(i);
                    if (inStream.isAttachment()) {
                        // 创建输出附件流
                        av::Stream outStream = outFmtCtx_.addStream();
                        coverStreamIndex_ = outStream.index();
                        // 复制 codecpar（图片格式/尺寸/extradata）
                        avcodec_parameters_copy(outStream.raw()->codecpar, inStream.raw()->codecpar);
                        outStream.raw()->codecpar->codec_tag = 0;
                        // 设置附件标记和 time_base
                        outStream.raw()->disposition = AV_DISPOSITION_ATTACHED_PIC;
                        outStream.raw()->time_base = {1, 90000};
                        // 复制封面数据包（增加引用计数）
                        av_packet_ref(&outStream.raw()->attached_pic, &inStream.raw()->attached_pic);
                        // 复制流元数据
                        av_dict_copy(&outStream.raw()->metadata, inStream.raw()->metadata, 0);
                        LOGI("已复制封面: streamIdx=%d, %dx%d, %d bytes, codec=%s",
                             coverStreamIndex_,
                             inStream.raw()->codecpar->width,
                             inStream.raw()->codecpar->height,
                             inStream.raw()->attached_pic.size,
                             avcodec_get_name(inStream.raw()->codecpar->codec_id));
                        break;
                    }
                }
            }

            LOGI("元数据复制完成: 源文件共 %d 条，输出容器 metadata 共 %d 条",
                 srcMetaCount, av_dict_count(outFmtCtx_.raw()->metadata));
        } else {
            coverStreamIndex_ = -1;
            LOGI("已跳过源文件元数据复制(copySourceMetadata=false)");
        }
    }

    // 合并用户手动添加的元数据（优先级高于源元数据，覆盖同名键）
    if (pendingMetadata_) {
        AVDictionaryEntry *e = nullptr;
        int merged = 0;
        while ((e = av_dict_get(pendingMetadata_, "", e, AV_DICT_IGNORE_SUFFIX))) {
            av_dict_set(&outFmtCtx_.raw()->metadata, e->key, e->value, 0);
            merged++;
        }
        LOGI("用户元数据已合并: %d 条, 输出容器 metadata 共 %d 条",
             merged, av_dict_count(outFmtCtx_.raw()->metadata));
        av_dict_free(&pendingMetadata_);
    }

    // 写文件头
    outFmtCtx_.writeHeader(ec);
    if (ec) {
        cout << String("写文件头失败: ", "Failed to write file header: ") << ec.message() << endl;
        cout << String("（提示: 输出扩展名对应的容器可能不支持所选编码器组合）",
                       "(Hint: the container for this output extension may not support the selected encoder combination)")
             << endl;
        LOGD("写文件头失败: %s \n(提示: 输出扩展名对应的容器可能不支持所选编码器组合)", ec.message().c_str());
        callJavaSetProgress(EncodeState::Failed);
        return ec.value();
    }

    if (hasVideo()) LOGI("视频码率: %li", venc_.bitRate());
    if (hasAudio()) {
        LOGI("音频码率: %li", aenc_.bitRate());
        LOGD("AFTER writeHeader: outAStream timeBase=%d/%d encTimeBase=%d/%d",
             outAStream_.raw()->time_base.num, outAStream_.raw()->time_base.den,
             aenc_.raw()->time_base.num, aenc_.raw()->time_base.den);
    }

    return 0;
}

// ============================
// 获取媒体信息
// ============================
bool FFmpeg::getMediaInfo() const {
    if (!fmtCtx_.isOpened()) {
        cout << String("未打开媒体文件", "Media file not opened") << endl;
        return false;
    }

    const AVFormatContext* rawCtx = fmtCtx_.raw();

    cout << String("===== 媒体信息 =====", "===== Media info =====") << endl;
    cout << String("文件路径: ", "File path: ") << url_ << endl;
    cout << String("封装格式: ", "Container format: ") <<
         (rawCtx->iformat ? String(rawCtx->iformat->name, rawCtx->iformat->name) : String("未知", "Unknown")) << endl;

    const int64_t fileSize = avio_size(rawCtx->pb);
    if ((fileSize / (1024.0 * 1024.0 * 1024.0 * 1024.0)) > 1.5)
        cout << String("文件大小(Tb): ", "File size (Tb): ") << (fileSize / (1024.0 * 1024.0 * 1024.0 * 1024.0)) << endl;
    else if (fileSize / (1024.0 * 1024.0 * 1024.0) > 1.5)
        cout << String("文件大小(Gb): ", "File size (Gb): ") << (fileSize / (1024.0 * 1024.0 * 1024.0)) << endl;
    else if (fileSize / (1024.0 * 1024.0) > 1.5)
        cout << String("文件大小(Mb): ", "File size (Mb): ") << (fileSize / (1024.0 * 1024.0)) << endl;
    else if (fileSize / (1024.0) > 1.5)
        cout << String("文件大小(Kb): ", "File size (Kb): ") << (fileSize / (1024.0)) << endl;
    else
        cout << String("文件大小(byte): ", "File size (byte): ") << fileSize << endl;

    if (rawCtx->duration != AV_NOPTS_VALUE) {
        const std::array<int, 4> duration =
                secondsToMicroseconds(rawCtx->duration / (AV_TIME_BASE / 1000));
        cout << String("时长: ", "Duration: ") << duration[0] << ":" << duration[1] << ":"
             << duration[2] << "." << duration[3] << endl;
    } else {
        cout << String("时长: 未知", "Duration: unknown") << endl;
    }

    if (rawCtx->bit_rate > 0) {
        cout << String("总码率: ", "Overall bitrate: ") << (rawCtx->bit_rate / 1000) << " kbps" << endl;
    } else {
        cout << String("总码率: 未知", "Overall bitrate: unknown") << endl;
    }

    AVDictionaryEntry* entry = nullptr;
    // 容器级元数据（FFmpeg 通用键名为 title/artist/album/date/language/comment）
    entry = av_dict_get(rawCtx->metadata, "title", nullptr, 0);
    if (entry && entry->value)
        cout << String("标题: ", "Title: ") << entry->value << endl;
    entry = av_dict_get(rawCtx->metadata, "artist", nullptr, 0);
    if (entry && entry->value)
        cout << String("艺术家: ", "Artist: ") << entry->value << endl;
    entry = av_dict_get(rawCtx->metadata, "album", nullptr, 0);
    if (entry && entry->value)
        cout << String("专辑: ", "Album: ") << entry->value << endl;
    entry = av_dict_get(rawCtx->metadata, "date", nullptr, 0);
    if (entry && entry->value)
        cout << String("日期: ", "Date: ") << entry->value << endl;
    entry = av_dict_get(rawCtx->metadata, "language", nullptr, 0);
    if (entry && entry->value)
        cout << String("语言: ", "Language: ") << entry->value << endl;
    entry = av_dict_get(rawCtx->metadata, "genre", nullptr, 0);
    if (entry && entry->value)
        cout << String("流派: ", "Genre: ") << entry->value << endl;
    entry = av_dict_get(rawCtx->metadata, "album_artist", nullptr, 0);
    if (entry && entry->value)
        cout << String("专辑艺术家: ", "Album artist: ") << entry->value << endl;
    entry = av_dict_get(rawCtx->metadata, "comment", nullptr, 0);
    if (entry && entry->value)
        cout << String("介绍: ", "Comment: ") << entry->value << endl;

    cout << String("流的数量: ", "Number of streams: ") << fmtCtx_.streamsCount() << endl;

    if (hasVideo() && !isPicture_) {
        AVStream* vStream = rawCtx->streams[videoStreamIndex_];
        AVRational frameRate = vStream->avg_frame_rate;

        cout << String("\n[视频流]", "\n[Video stream]") << endl;
        cout << String("  流索引: ", "  Stream index: ") << videoStreamIndex_ << endl;
        cout << String("  分辨率: ", "  Resolution: ") << vdec_.width() << "x" << vdec_.height() << endl;

        const char* pixName = av_get_pix_fmt_name(vdec_.pixelFormat());
        cout << String("  像素格式: ", "  Pixel format: ") << (pixName ? String(pixName, pixName) : String("未知", "Unknown")) << endl;

        if (frameRate.den > 0 && frameRate.num > 0) {
            cout << String("  帧率: ", "  Frame rate: ") << av_q2d(frameRate) << " fps" << endl;
        }

        AVCodecParameters* codecpar = vStream->codecpar;
        cout << String("  编码器: ", "  Codec: ") << avcodec_get_name(codecpar->codec_id) << endl;
        if (codecpar->bit_rate > 0) {
            cout << String("  码率: ", "  Bitrate: ") << (codecpar->bit_rate / 1000) << " kbps" << endl;
        }
    }

    if (hasAudio()) {
        AVStream* aStream = rawCtx->streams[audioStreamIndex_];

        cout << String("\n[音频流]", "\n[Audio stream]") << endl;
        cout << String("  流索引: ", "  Stream index: ") << audioStreamIndex_ << endl;
        cout << String("  采样率: ", "  Sample rate: ") << adec_.sampleRate() << " Hz" << endl;

        char chLayoutDesc[256] = {0};
        av_channel_layout_describe(&adec_.raw()->ch_layout, chLayoutDesc, sizeof(chLayoutDesc));
        cout << String("  声道布局: ", "  Channel layout: ") << chLayoutDesc << endl;

        AVCodecParameters* codecpar = aStream->codecpar;
        cout << String("  编码器: ", "  Codec: ") << avcodec_get_name(codecpar->codec_id) << endl;

        if (codecpar->bit_rate > 0) {
            cout << String("  码率: ", "  Bitrate: ") << (codecpar->bit_rate / 1000) << " kbps" << endl;
        }

        // 流级元数据（部分容器如 MP3/ID3 的标签存放在流级别而非容器级）
        entry = nullptr;
        entry = av_dict_get(aStream->metadata, "artist", nullptr, 0);
        if (entry && entry->value)
            cout << String("  艺术家: ", "  Artist: ") << entry->value << endl;
        entry = av_dict_get(aStream->metadata, "album", nullptr, 0);
        if (entry && entry->value)
            cout << String("  专辑: ", "  Album: ") << entry->value << endl;
        entry = av_dict_get(aStream->metadata, "encoder", nullptr, 0);
        if (entry && entry->value)
            cout << String("  编码器: ", "  Codec: ") << entry->value << endl;
        entry = av_dict_get(aStream->metadata, "genre", nullptr, 0);
        if (entry && entry->value)
            cout << String("  流派: ", "  Genre: ") << entry->value << endl;
        entry = av_dict_get(aStream->metadata, "album_artist", nullptr, 0);
        if (entry && entry->value)
            cout << String("  专辑艺术家: ", "  Album artist: ") << entry->value << endl;
    }

    if (hasVideo() && isPicture_) {
        AVStream* pStream = rawCtx->streams[videoStreamIndex_];

        cout << String("\n[图片流]", "\n[Picture stream]") << endl;
        cout << String("  流索引: ", "  Stream index: ") << videoStreamIndex_ << endl;
        cout << String("  分辨率: ", "  Resolution: ") << pStream->codecpar->height << "x" << pStream->codecpar->width << endl;
        cout << String("  Alpha格式: ", "Alpha format: ") << av_get_pix_fmt_name(static_cast<AVPixelFormat>(pStream->codecpar->format));
    }

    cout.flush();
    return true;
}


// ============================
// 编码完整文件
// ============================
int FFmpeg::encodeToFile() {
    return encodeToFile(EncodeOptions{});
}

// ============================
// 编码循环（唯一实现）：区间截取 + 可选亮度/伽马
// 亮度/伽马偏离默认值时自动插入 eq 滤镜
// ============================
int FFmpeg::encodeToFile(const EncodeOptions& opts) {
    const uint64_t startTimeUs  = opts.startTimeUs;
    const uint64_t endTimeUs    = opts.endTimeUs;
    const int8_t brightness     = opts.brightness;
    const float gamma           = opts.gamma;
    const bool adjustBrightness = (brightness != 0 || gamma != 1.0f);
    const bool extraAudioFile   = opts.extraAudioFile || useExtraAudio_;

    if (adjustBrightness) {
        cout << String("亮度调整: ", "Bright adjust: ")
             << "brightness=" << (int)brightness << " gamma=" << gamma << endl;
    }

    LOGI("遍码线程: %hhu", encodeThreads);
    if (!outFmtCtx_.isOpened()) {
        cout << String("输出未初始化...", "Output file hasn't been inited...") << endl;
        LOGD("输出未初始化...");
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }

    // ========== 纯复制（提取音轨）：不解码、不编码，逐包搬运 ==========
    if (streamCopy_) {
        AVStream* inSt  = fmtCtx_.raw()->streams[streamCopyIndex_];
        AVStream* outSt = outFmtCtx_.raw()->streams[0];
        const auto totalDur = getDuration();   // std::optional<uint64_t>

        int64_t lastPercent = -1;
        int64_t lastPts = AV_NOPTS_VALUE;
        auto lastProgressTime = std::chrono::steady_clock::now();

        while (true) {
            std::error_code readEc;
            av::Packet pkt = fmtCtx_.readPacket(readEc);
            if (readEc || !pkt) break;
            if (pkt.streamIndex() != streamCopyIndex_) continue;   // 丢弃视频/字幕等其他流

            // 源流时间基 → 输出流时间基
            av_packet_rescale_ts(pkt.raw(), inSt->time_base, outSt->time_base);
            pkt.raw()->stream_index = 0;   // 输出只有一条流
            pkt.raw()->pos = -1;
            if (pkt.raw()->pts != AV_NOPTS_VALUE) lastPts = pkt.raw()->pts;

            std::error_code writeEc;
            outFmtCtx_.writePacket(pkt, writeEc);
            if (writeEc) {
                LOGD("写包失败: %s", writeEc.message().c_str());
                continue;
            }

            // 进度（100ms 节流）
            const auto now = std::chrono::steady_clock::now();
            if (totalDur && *totalDur > 0 && lastPts != AV_NOPTS_VALUE &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - lastProgressTime).count() >= 100) {
                int64_t ptsUs = av_rescale_q(lastPts, outSt->time_base, AV_TIME_BASE_Q);
                int percent = (int)(ptsUs * 100 / (int64_t)*totalDur);
                if (percent > 100) percent = 100;
                if (percent > lastPercent) {
                    cout << String("进度: ", "Progress:") << percent << "%" << endl;
                    callJavaSetProgress(EncodeState::Encoding, ptsUs / 1000, *totalDur / 1000, percent);
                    lastPercent = percent;
                    lastProgressTime = now;
                }
            }
        }

        // 修正流 duration（部分 muxer 依赖该字段，需在 writeTrailer 之前设置）
        if (lastPts != AV_NOPTS_VALUE) outSt->duration = lastPts;

        std::error_code trailerEc;
        outFmtCtx_.writeTrailer(trailerEc);
        if (trailerEc) {
            cout << String("写文件尾失败: ", "Failed to write file trailer: ") << trailerEc.message() << endl;
            callJavaSetProgress(EncodeState::Failed);
            return trailerEc.value();
        }

        if (totalDur && *totalDur > 0) {
            cout << String("进度: 100%", "Progress: 100%") << endl;
            callJavaSetProgress(EncodeState::Encoding, *totalDur / 1000, *totalDur / 1000, 100);
        }
        callJavaSetProgress(EncodeState::Done);
        cout << String("音频提取完成", "Audio extraction completed") << endl;
        cout.flush();
        return 0;
    }

    // 重封装, 搬包
    if (remuxAll_) {
        const auto totalDur = getDuration();
        int8_t lastPercent = -1;
        int64_t maxPtsUs = 0;
        // 各输出流上一条已写入的 dts，用于修正源 dts 重复
        std::vector<int64_t> lastDts(outFmtCtx_.raw()->nb_streams, AV_NOPTS_VALUE);
        int writtenPackets = 0;
        int writeFailCount = 0;
        std::vector<int> okPerStream(outFmtCtx_.raw()->nb_streams, 0);
        std::vector<int> failPerStream(outFmtCtx_.raw()->nb_streams, 0);
        auto lastProgressTime = std::chrono::steady_clock::now();

        while (true) {
            std::error_code readEc;
            av::Packet pkt = fmtCtx_.readPacket(readEc);
            if (readEc || !pkt) break;

            auto it = std::find_if(streamCopyMap_.begin(), streamCopyMap_.end(),
                         [&](const auto& p) {
                return p.first == pkt.streamIndex();
            });
            if (it == streamCopyMap_.end()) continue; // 如果pkt的索引不是map中的任一流, 就丢掉

            av::Stream iSt = fmtCtx_.stream(it->first);
            av::Stream oSt = outFmtCtx_.stream(it->second);

            const int64_t rawPts = pkt.raw()->pts;
            const int64_t rawDts = pkt.raw()->dts;

            av_packet_rescale_ts(pkt.raw(), iSt.timeBase(), oSt.timeBase());
            pkt.setStreamIndex(it->second);
            pkt.raw()->pos = -1;

            // 源缺 dts 时用 pts 顶替；重复的 dts 向后推，但不能越过 pts（否则 muxer 判为无效数据）
            if (pkt.raw()->dts == AV_NOPTS_VALUE) pkt.raw()->dts = pkt.raw()->pts;
            if (pkt.raw()->dts != AV_NOPTS_VALUE && lastDts[it->second] != AV_NOPTS_VALUE &&
                pkt.raw()->dts <= lastDts[it->second]) {
                int64_t fixed = lastDts[it->second] + 1;
                if (pkt.raw()->pts != AV_NOPTS_VALUE && fixed > pkt.raw()->pts)
                    fixed = pkt.raw()->pts;
                if (fixed > lastDts[it->second]) pkt.raw()->dts = fixed;
            }
            if (pkt.raw()->dts != AV_NOPTS_VALUE) lastDts[it->second] = pkt.raw()->dts;

            if (pkt.raw()->pts != AV_NOPTS_VALUE) {
                int64_t us = av_rescale_q(pkt.raw()->pts, oSt.timeBase(), AV_TIME_BASE_Q);
                if (us > maxPtsUs) maxPtsUs = us;
            }

            std::error_code writeEc;

            outFmtCtx_.writePacket(pkt, writeEc);
            if (writeEc) {
                if (writeFailCount < 10) {
                    cout << String("写包失败(流 ", "Write packet failed (stream ") << it->second
                         << String(") pts=", ") pts=") << pkt.raw()->pts
                         << String(" dts=", " dts=") << pkt.raw()->dts
                         << String(" rawPts=", " rawPts=") << rawPts
                         << String(" rawDts=", " rawDts=") << rawDts
                         << String(" in_tb=", " in_tb=") << iSt.raw()->time_base.num << "/" << iSt.raw()->time_base.den
                         << String(" out_tb=", " out_tb=") << oSt.raw()->time_base.num << "/" << oSt.raw()->time_base.den
                         << String(" size=", " size=") << pkt.raw()->size
                         << String(" si=", " si=") << pkt.raw()->stream_index
                         << String(" nb=", " nb=") << outFmtCtx_.raw()->nb_streams
                         << String(" dur=", " dur=") << pkt.raw()->duration
                         << String(" flags=", " flags=") << pkt.raw()->flags
                         << ": " << writeEc.message() << endl;
                }
                writeFailCount++;
                failPerStream[it->second]++;
                continue;
            }
            writtenPackets++;
            okPerStream[it->second]++;

            auto now = std::chrono::steady_clock::now();
            if (totalDur && *totalDur > 0 &&
                std::chrono::duration_cast<std::chrono::milliseconds>(now - lastProgressTime).count() >= 100) {
                int percent = (int)(maxPtsUs * 100 / (int64_t)*totalDur);
                if (percent > 100) percent = 100;
                if (percent > lastPercent) {
                    cout << String("进度: ", "Progress:") << percent << "%" << endl;
                    callJavaSetProgress(EncodeState::Encoding, maxPtsUs / 1000, *totalDur / 1000, percent);
                    lastPercent = percent;
                    lastProgressTime = now;
                }
            }
        }

        // 修正流 duration（部分 muxer 依赖该字段，需在 writeTrailer 之前设置）
        for (auto &p : streamCopyMap_) {
            AVStream* inRaw  = fmtCtx_.raw()->streams[p.first];
            AVStream* outRaw = outFmtCtx_.raw()->streams[p.second];
            if (inRaw->duration != AV_NOPTS_VALUE)
                outRaw->duration = av_rescale_q(inRaw->duration, inRaw->time_base, outRaw->time_base);
        }

        std::error_code trailerEc;
        outFmtCtx_.writeTrailer(trailerEc);
        if (writtenPackets == 0) {
            cout << String("没有任何数据包写入成功，输出文件无效", "No packet was written, output file is invalid") << endl;
        } else {
            cout << String("写入数据包: ", "Packets written: ") << writtenPackets
                 << String("，写包失败: ", ", failed: ") << writeFailCount << endl;
            for (size_t i = 0; i < okPerStream.size(); ++i) {
                if (okPerStream[i] || failPerStream[i])
                    cout << String("输出流 ", "Output stream ") << i
                         << String(": 成功 ", ": ok ") << okPerStream[i]
                         << String(", 失败 ", ", failed ") << failPerStream[i] << endl;
            }
        }
        if (trailerEc) {
            cout << String("写文件尾失败...", "Failed to write trailer...") << endl;
            LOGD("写文件尾失败...");
            callJavaSetProgress(EncodeState::Failed);
            return trailerEc.value();
        }
        callJavaSetProgress(EncodeState::Done);
        cout << String("编码完成！", "Encoding completed!") << endl;
        cout.flush();
        return 0;
    }

    bool videoStreamOk = venc_.isOpened() && outVStream_.isValid();
    bool audioStreamOk = aenc_.isOpened() && outAStream_.isValid();

    if (!videoStreamOk && !audioStreamOk) {
        cout << String("音视频输出流均未建立，编码取消...", "Neither video nor audio output stream was created, encoding cancelled...") << endl;
        LOGD("没有视频和音频流, 编码结束");
        callJavaSetProgress(EncodeState::Failed);
        return -EINVAL;
    }

    std::error_code ec;
    int outWidth = videoStreamOk ? venc_.width() : 0;
    int outHeight = videoStreamOk ? venc_.height() : 0;
    AVSampleFormat outSampleFmt = audioStreamOk ? aenc_.sampleFormat().get() : AV_SAMPLE_FMT_NONE;

    // 音频 FIFO 与帧大小（从已打开的编码器读取）
    AVAudioFifo *afifo = nullptr;
    int encFrameSize = 0;
    bool varFrameSize = false;
    int outChannels = 0;
    uint64_t outChannelMask = 0;
    if (audioStreamOk) {
        encFrameSize = aenc_.raw()->frame_size;
        varFrameSize = !!(aenc_.raw()->codec->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE);
        outChannels = aenc_.raw()->ch_layout.nb_channels;
        outChannelMask = aenc_.raw()->ch_layout.u.mask;
        if (outChannelMask == 0) {
            AVChannelLayout defLayout = {};
            av_channel_layout_default(&defLayout, outChannels);
            outChannelMask = defLayout.u.mask;
        }
        if (!varFrameSize && encFrameSize > 0) {
            afifo = av_audio_fifo_alloc(outSampleFmt, outChannels, encFrameSize * 4);
        }
    }

    // 视频滤镜图（第一帧到达时初始化，因为需要源格式/尺寸/time_base）
    AVFilterGraph *filterGraph = nullptr;
    AVFilterContext *buffersrcCtx = nullptr;
    AVFilterContext *buffersinkCtx = nullptr;
    bool filterInited = false;

    int64_t aEncNextPts = 0;
    int64_t vEncNextPts = 0;
    int writtenVPkts = 0;
    int writtenAPkts = 0;
    AVRational vInTimeBase = {0, 0};
    AVRational aInTimeBase = {0, 0};
    if (videoStreamOk) vInTimeBase = fmtCtx_.raw()->streams[videoStreamIndex_]->time_base;

    if (audioStreamOk) aInTimeBase = extraAudioFile ?
            extraFmtCtx_.raw()->streams[extraAudioStreamIndex_]->time_base :
            fmtCtx_.raw()->streams[audioStreamIndex_]->time_base;

    // 帧率转换：目标帧率低于源帧率时丢帧，保持音视频同步
    double srcFps = 25.0;
    double targetFps = srcFps;
    double frameAccum = 0.0;
    if (videoStreamOk) {
        AVRational sfr = fmtCtx_.raw()->streams[videoStreamIndex_]->avg_frame_rate;
        if (sfr.num > 0 && sfr.den > 0) srcFps = av_q2d(sfr);
        if (venc_.raw()->framerate.num > 0 && venc_.raw()->framerate.den > 0)
            targetFps = av_q2d(venc_.raw()->framerate);
        if (targetFps > srcFps) targetFps = srcFps;
    }

    // 时间进度：总时长（微秒），未知则回退到包数进度
    // startTimeUs / endTimeUs 均为微秒单位（AV_TIME_BASE）
    int64_t totalDurationUs = fmtCtx_.raw()->duration;
    int64_t currentTimeUs = 0;
    if (endTimeUs != static_cast<uint64_t>(-1)) {
        if (endTimeUs > startTimeUs) totalDurationUs = (int64_t)(endTimeUs - startTimeUs);
        else {
            cout << String("设置时间失败...", "Failed to set time range...") << endl;
            callJavaSetProgress(EncodeState::Failed);
            return -EINVAL;
        }
    }
    const bool durationKnown = (totalDurationUs > 0 && totalDurationUs != AV_NOPTS_VALUE);

    cout << String("编码线程: ", "Encoding threads: ") << static_cast<int>(encodeThreads) << endl;
    cout << String("正在编码...", "Encoding...") << endl;

    // 写包 lambda
    int64_t audioPktPts = 0;  // 手动维护音频包 pts（opus 编码器会忽略输入 pts）
    auto writePkt = [&](av::Packet &pkt, const av::Stream &st, const AVRational &encTb,
                         int64_t frameNbSamples) -> bool {
        if (!st.isValid() || !pkt) return false;
        AVPacket *rawPkt = pkt.raw();
        rawPkt->stream_index = st.index();
        bool isAudioPkt = (st.index() == outAStream_.index());
        // 补 duration：音频用样本数，视频每帧占 1 个编码器 time_base 单位
        if (rawPkt->duration <= 0) {
            if (isAudioPkt) {
                if (frameNbSamples > 0) {
                    rawPkt->duration = frameNbSamples;
                } else if (aenc_.isOpened() && aenc_.raw()->frame_size > 0) {
                    rawPkt->duration = aenc_.raw()->frame_size;
                }
            } else {
                rawPkt->duration = 1;
            }
        }
        // FFmpeg 内置原生 opus 编码器会忽略输入 frame->pts，
        // 自己维护一个从 0 开始的内部 pts 计数器，导致输出包的 pts 完全错误。
        // 这里对所有音频包手动维护 pts 序列，不依赖编码器输出的 pts。
        if (isAudioPkt) {
            rawPkt->pts = audioPktPts;
            rawPkt->dts = audioPktPts;
            audioPktPts += rawPkt->duration > 0 ? rawPkt->duration : 1;
        }
        std::error_code writeEc;
        outFmtCtx_.writePacket(pkt, writeEc);
        if (writeEc) {
            LOGD("写包失败: %s", writeEc.message().c_str());
            return false;
        }
        return true;
    };

    // 视频帧编码 lambda：滤镜链(eq→format→scale) → 编码
    auto feedVideoFrame = [&](av::VideoFrame &decFrame) {
        if (!venc_.isOpened() || !decFrame) return;
        // 帧率转换：目标帧率低于源帧率时按比例丢帧
        if (targetFps < srcFps - 0.01) {
            frameAccum += targetFps;
            if (frameAccum < srcFps) return;  // 丢帧
            frameAccum -= srcFps;
        }
        // 更新时间进度（取max，B帧乱序时进度不回退）
        if (durationKnown && decFrame.raw()->pts != AV_NOPTS_VALUE && vInTimeBase.num > 0) {
            int64_t frameUs = av_rescale_q(decFrame.raw()->pts, vInTimeBase, AV_TIME_BASE_Q);
            if (frameUs > currentTimeUs) currentTimeUs = frameUs;
        }
        // 时间范围过滤：起始时间之前 / 截止时间之后的帧不编码
        if (currentTimeUs < (int64_t)startTimeUs) return;
        if (endTimeUs != static_cast<uint64_t>(-1) && currentTimeUs > (int64_t)endTimeUs) return;

        // 第一帧时初始化滤镜图
        if (!filterInited && videoStreamOk) {
            filterGraph = avfilter_graph_alloc();
            if (filterGraph) {
                char args[512];
                AVRational tb = vInTimeBase.num > 0 ? vInTimeBase : (AVRational){1, 25};
                AVRational fr = fmtCtx_.raw()->streams[videoStreamIndex_]->avg_frame_rate;
                if (fr.den <= 0 || fr.num <= 0) fr = {25, 1};
                snprintf(args, sizeof(args),
                         "video_size=%dx%d:pix_fmt=%d:time_base=%d/%d:pixel_aspect=%d/%d:frame_rate=%d/%d",
                         decFrame.width(), decFrame.height(), decFrame.raw()->format,
                         tb.num, tb.den, 1, 1, fr.num, fr.den);

                const AVFilter *buffersrc  = avfilter_get_by_name("buffer");
                const AVFilter *buffersink = avfilter_get_by_name("buffersink");
                if (buffersrc && buffersink &&
                    avfilter_graph_create_filter(&buffersrcCtx, buffersrc, "in", args, nullptr, filterGraph) >= 0 &&
                    avfilter_graph_create_filter(&buffersinkCtx, buffersink, "out", nullptr, nullptr, filterGraph) >= 0) {

                    // 滤镜链：可选 eq(亮度/伽马) → format(编码器格式) → scale(输出尺寸)
                    // eq brightness 范围 -1.0~1.0，当前 -100~100 除以 100
                    char filterDesc[256];
                    const char *encFmtName = av_get_pix_fmt_name(venc_.raw()->pix_fmt);
                    if (adjustBrightness) {
                        float eqBright = brightness / 128.0f;
                        snprintf(filterDesc, sizeof(filterDesc),
                                 "eq=brightness=%.4f:gamma=%.4f,format=%s,scale=%d:%d",
                                 eqBright, gamma, encFmtName ? encFmtName : "yuv420p",
                                 outWidth, outHeight);
                    } else {
                        snprintf(filterDesc, sizeof(filterDesc),
                                 "format=%s,scale=%d:%d",
                                 encFmtName ? encFmtName : "yuv420p",
                                 outWidth, outHeight);
                    }

                    AVFilterInOut *outputs = avfilter_inout_alloc();
                    AVFilterInOut *inputs  = avfilter_inout_alloc();
                    outputs->name       = av_strdup("in");
                    outputs->filter_ctx = buffersrcCtx;
                    outputs->pad_idx    = 0;
                    outputs->next       = nullptr;
                    inputs->name        = av_strdup("out");
                    inputs->filter_ctx  = buffersinkCtx;
                    inputs->pad_idx     = 0;
                    inputs->next        = nullptr;

                    if (avfilter_graph_parse_ptr(filterGraph, filterDesc, &inputs, &outputs, nullptr) >= 0 &&
                        avfilter_graph_config(filterGraph, nullptr) >= 0) {
                        filterInited = true;
                        LOGD("滤镜初始化成功: %s", filterDesc);
                    } else {
                        LOGD("滤镜图解析/配置失败，回退直接编码");
                        avfilter_inout_free(&inputs);
                        avfilter_inout_free(&outputs);
                    }
                    avfilter_inout_free(&inputs);
                    avfilter_inout_free(&outputs);
                }
            }
            if (!filterInited) {
                LOGD("滤镜初始化失败，回退到直接编码（不做格式转换/缩放/亮度）");
            }
        }

        // 通过滤镜处理帧
        if (filterInited) {
            if (av_buffersrc_add_frame_flags(buffersrcCtx, decFrame.raw(), AV_BUFFERSRC_FLAG_KEEP_REF) < 0)
                return;
            while (true) {
                av::VideoFrame filtFrame;
                int ret = av_buffersink_get_frame(buffersinkCtx, filtFrame.raw());
                if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
                if (ret < 0) return;

                filtFrame.raw()->pts = vEncNextPts;
                vEncNextPts++;
                std::error_code encEc;
                av::Packet encPkt = venc_.encode(filtFrame, encEc);
                if (encEc) {
                    LOGD("视频编码错误: %s", encEc.message().c_str());
                    return;
                }
                if (writePkt(encPkt, outVStream_, venc_.raw()->time_base, 0)) {
                    ++writtenVPkts;
                }
            }
        } else {
            // 回退：滤镜不可用时直接编码（要求源格式与编码器格式一致）
            decFrame.raw()->pts = vEncNextPts;
            vEncNextPts++;
            std::error_code encEc;
            av::Packet encPkt = venc_.encode(decFrame, encEc);
            if (encEc) {
                LOGD("视频编码错误: %s", encEc.message().c_str());
                return;
            }
            if (writePkt(encPkt, outVStream_, venc_.raw()->time_base, 0)) {
                ++writtenVPkts;
            }
        }
    };

    // 音频样本编码 lambda
    auto feedAudioSamples = [&](av::AudioSamples &decSamples) {
        if (!swrCtx_ || !aenc_.isOpened() || !decSamples) return;
        // 更新时间进度（与视频取max，音视频不同步时进度取较大者）
        // 外部音频模式不让音频参与进度：否则音频时间轴会先把进度顶到 100%，
        // 而主循环还在处理剩余视频，看起来像“卡在 100% 不结束”
        if (!extraAudioFile && durationKnown && decSamples.raw()->pts != AV_NOPTS_VALUE && aInTimeBase.num > 0) {
            int64_t samplesUs = av_rescale_q(decSamples.raw()->pts, aInTimeBase, AV_TIME_BASE_Q);
            if (samplesUs > currentTimeUs) currentTimeUs = samplesUs;
        }
        // 时间范围过滤：起始时间之前 / 截止时间之后的样本不编码
        if (currentTimeUs < (int64_t)startTimeUs) return;
        if (endTimeUs != static_cast<uint64_t>(-1) && currentTimeUs > (int64_t)endTimeUs) return;
        int dstNbSamples = swr_get_out_samples(swrCtx_, decSamples.samplesCount());
        if (dstNbSamples <= 0) return;
        av::AudioSamples encSamples(outSampleFmt, dstNbSamples,
                                    outChannelMask, aenc_.sampleRate());
        int swrRet = swr_convert(swrCtx_,
                                 encSamples.raw()->data, dstNbSamples,
                                 (const uint8_t **) decSamples.raw()->data,
                                 decSamples.samplesCount());
        if (swrRet < 0) return;
        if (afifo) {
            av_audio_fifo_write(afifo, (void **) encSamples.raw()->data, swrRet);
            while (av_audio_fifo_size(afifo) >= encFrameSize) {
                av::AudioSamples encFrame(outSampleFmt, encFrameSize,
                                          outChannelMask, aenc_.sampleRate());
                av_audio_fifo_read(afifo, (void **) encFrame.raw()->data, encFrameSize);
                encFrame.raw()->pts = aEncNextPts;
                aEncNextPts += encFrameSize;
                std::error_code encEc;
                av::Packet encPkt = aenc_.encode(encFrame, encEc);
                if (encEc) {
                    LOGD("音频编码错误: %s", encEc.message().c_str());
                    return;
                }
                if (writePkt(encPkt, outAStream_, aenc_.raw()->time_base, encFrameSize)) {
                    ++writtenAPkts;
                }
            }
        } else {
            encSamples.raw()->nb_samples = swrRet;
            encSamples.raw()->pts = aEncNextPts;
            int64_t nbSmpl = swrRet;
            aEncNextPts += nbSmpl;
            std::error_code encEc;
            av::Packet encPkt = aenc_.encode(encSamples, encEc);
            if (encEc) {
                LOGD("音频编码错误: %s", encEc.message().c_str());
                return;
            }
            if (writePkt(encPkt, outAStream_, aenc_.raw()->time_base, nbSmpl)) {
                ++writtenAPkts;
            }
        }
    };

    bool extraAudioEof = false;

    auto pullAnExtraAudioPacket = [&]() {
        if (extraAudioEof || !audioStreamOk) return;
        while (true) {
            std::error_code readEc;
            av::Packet pkt = extraFmtCtx_.readPacket(readEc);
            if (readEc || !pkt) { extraAudioEof = true; return; }
            if (pkt.streamIndex() != extraAudioStreamIndex_) continue;

            std::error_code decEc;
            av::AudioSamples dst = extraAdec_.decode(pkt, decEc);
            if (decEc) { LOGD("外部音频解码错误: %s", decEc.message().c_str()); continue; }
            if (dst) feedAudioSamples(dst);
            return;
        }
    };

    // ========== 起始时间 seek：跳到 startTimeUs 前的最近关键帧，避免从 0 秒逐包解码 ==========
    if (startTimeUs > 0) {
        // 优先用视频流 seek（有关键帧），无视频则用音频流
        int seekStreamIndex = hasVideo() ? videoStreamIndex_ :
                              (hasAudio() ? audioStreamIndex_ : -1);
        if (seekStreamIndex >= 0) {
            AVRational seekTb = fmtCtx_.raw()->streams[seekStreamIndex]->time_base;
            // 微秒 → 目标流 time_base 单位
            int64_t seekTs = av_rescale_q((int64_t)startTimeUs, AV_TIME_BASE_Q, seekTb);
            // AVSEEK_FLAG_BACKWARD：跳到不超过目标时间的最近关键帧
            int seekRet = av_seek_frame(fmtCtx_.raw(), seekStreamIndex, seekTs, AVSEEK_FLAG_BACKWARD);
            if (seekRet >= 0) {
                // seek 后必须 flush 解码器缓冲，否则会输出旧位置的帧
                if (videoStreamOk) avcodec_flush_buffers(vdec_.raw());
                if (audioStreamOk) avcodec_flush_buffers(adec_.raw());
                LOGD("seek 成功: stream=%d targetTs=%lld startTimeUs=%llu",
                     seekStreamIndex, (long long)seekTs, (unsigned long long)startTimeUs);
            } else {
                LOGD("seek 失败，回退到从开头解码: ret=%d", seekRet);
            }
        }
    }

    // 写封面数据包（纯音频文件的附件流）
    if (coverStreamIndex_ >= 0) {
        av::Stream coverStream = outFmtCtx_.stream(coverStreamIndex_);
        if (coverStream.isValid() && coverStream.raw()->attached_pic.size > 0) {
            av::Packet coverPkt;
            av_packet_ref(coverPkt.raw(), &coverStream.raw()->attached_pic);
            coverPkt.raw()->stream_index = coverStreamIndex_;
            coverPkt.raw()->pts = 0;
            coverPkt.raw()->dts = 0;
            coverPkt.raw()->duration = 0;
            std::error_code coverEc;
            outFmtCtx_.writePacket(coverPkt, coverEc);
            if (coverEc) {
                LOGD("写封面包失败: %s", coverEc.message().c_str());
            } else {
                LOGI("封面包已写入: %d bytes", coverPkt.raw()->size);
            }
        }
    }

    // ========== 主循环：读包 → 解码 → 编码 ==========
    int processedPkts = 0;
    int lastPercent = -1;
    auto lastProgressTime = std::chrono::steady_clock::now();
    while (true) {
        std::error_code readEc;
        av::Packet pkt = fmtCtx_.readPacket(readEc);
        if (readEc) { LOGD("读包结束/出错: %s", readEc.message().c_str()); break; }
        if (!pkt) break;
        bool isVideo = (videoStreamOk && pkt.streamIndex() == videoStreamIndex_);
        bool isAudio = (audioStreamOk && !extraAudioFile && pkt.streamIndex() == audioStreamIndex_);
        if (!isVideo && !isAudio) continue;
        ++processedPkts;

        // 进度回调节流：距上次 >=100ms 且百分比前进；无时长时 500ms 报一次已处理包数并检查是否取消编码
        const auto now = std::chrono::steady_clock::now();
        const int64_t sinceLastMs =
                std::chrono::duration_cast<std::chrono::milliseconds>(now - lastProgressTime).count();
        if (durationKnown) {
            if (sinceLastMs >= 100) {
                int64_t elapsedUs = (currentTimeUs > (int64_t)startTimeUs)
                                        ? (currentTimeUs - (int64_t)startTimeUs) : 0;
                int percent = (int)(elapsedUs * 100 / totalDurationUs);
                if (percent > 100) percent = 100;
                if (percent > lastPercent) {
                    callJavaSetProgress(EncodeState::Encoding, currentTimeUs / 1000,
                                        totalDurationUs / 1000, percent);
                    lastPercent = percent;
                    lastProgressTime = now;
                }
                if (g_encodeCanceled) break;
            }
        } else if (sinceLastMs >= 500) {
            cout << String("进度: 已处理 ", "Progress: processed ") << processedPkts
                 << String(" 包", " packets") << endl;
            callJavaSetProgress(EncodeState::Encoding);
            lastProgressTime = now;
            if (g_encodeCanceled) break;
        }
        if (isVideo && venc_.isOpened()) {
            std::error_code decEc;
            av::VideoFrame decFrame = vdec_.decode(pkt, decEc);
            if (decEc) { LOGD("视频解码错误: %s", decEc.message().c_str()); continue; }
            if (decFrame) feedVideoFrame(decFrame);
        }
        if (isAudio && swrCtx_ && !extraAudioFile) {
            std::error_code decEc;
            av::AudioSamples decSamples = adec_.decode(pkt, decEc);
            if (decEc) { LOGD("音频解码错误: %s", decEc.message().c_str()); continue; }
            if (decSamples) feedAudioSamples(decSamples);
        }
        if (extraAudioFile && audioStreamOk) {
            pullAnExtraAudioPacket();
        }
        // 截止判断：feed 内部已过滤当前帧，这里用于及时退出主循环（避免解码剩余全部文件）
        if (endTimeUs != static_cast<uint64_t>(-1) && currentTimeUs > (int64_t)endTimeUs) break;
    }

    // 外部音频的解码器收尾（注意：flush 的是解码器；音频编码器由后面的
    // “冲刷 swr 缓冲与音频 FIFO”和“冲刷编码器”两步统一收尾）
    if (extraAudioFile && audioStreamOk) {
        avcodec_send_packet(extraAdec_.raw(), nullptr);
        while (true) {
            std::error_code decEc;
            av::AudioSamples dst = extraAdec_.decode(av::Packet(),decEc);
            if (decEc || !dst) break;
            feedAudioSamples(dst);
        }
    }

    // ========== 冲刷解码器 ==========
    if (videoStreamOk) {
        avcodec_send_packet(vdec_.raw(), nullptr);
        while (true) {
            std::error_code decEc;
            av::VideoFrame decFrame = vdec_.decode(av::Packet(), decEc);
            if (decEc || !decFrame) break;
            feedVideoFrame(decFrame);
        }
    }
    if (audioStreamOk && swrCtx_ && !extraAudioFile) {
        avcodec_send_packet(adec_.raw(), nullptr);
        while (true) {
            std::error_code decEc;
            av::AudioSamples decSamples = adec_.decode(av::Packet(), decEc);
            if (decEc || !decSamples) break;
            feedAudioSamples(decSamples);
        }
    }

    // ========== 冲刷 swr 缓冲与音频 FIFO ==========
    if (audioStreamOk && swrCtx_) {
        while (true) {
            int avail = swr_get_out_samples(swrCtx_, 0);
            if (avail <= 0) break;
            av::AudioSamples encSamples(outSampleFmt, avail,
                                        outChannelMask, aenc_.sampleRate());
            int swrRet = swr_convert(swrCtx_, encSamples.raw()->data, avail, nullptr, 0);
            if (swrRet <= 0) break;
            if (afifo) {
                av_audio_fifo_write(afifo, (void **) encSamples.raw()->data, swrRet);
            } else {
                encSamples.raw()->nb_samples = swrRet;
                encSamples.raw()->pts = aEncNextPts;
                int64_t nbSmpl = swrRet;
                aEncNextPts += nbSmpl;
                std::error_code encEc;
                av::Packet encPkt = aenc_.encode(encSamples, encEc);
                if (writePkt(encPkt, outAStream_, aenc_.raw()->time_base, nbSmpl)) {
                    ++writtenAPkts;
                }
            }
        }
        if (afifo) {
            while (av_audio_fifo_size(afifo) > 0) {
                int fifoSize = av_audio_fifo_size(afifo);
                int n = (fifoSize < encFrameSize) ? fifoSize : encFrameSize;
                av::AudioSamples encFrame(outSampleFmt, n,
                                          outChannelMask, aenc_.sampleRate());
                av_audio_fifo_read(afifo, (void **) encFrame.raw()->data, n);
                encFrame.raw()->pts = aEncNextPts;
                aEncNextPts += n;
                std::error_code encEc;
                av::Packet encPkt = aenc_.encode(encFrame, encEc);
                if (writePkt(encPkt, outAStream_, aenc_.raw()->time_base, n)) {
                    ++writtenAPkts;
                }
            }
        }
    }

    // ========== 冲刷编码器 ==========
    if (videoStreamOk) {
        int guard = 0;
        while (guard++ < 100000) {
            std::error_code encEc;
            av::Packet encPkt = venc_.encode(encEc);
            if (encEc) break;
            if (!encPkt) break;
            if (writePkt(encPkt, outVStream_, venc_.raw()->time_base, 0)) {
                ++writtenVPkts;
            }
        }
    }
    if (audioStreamOk) {
        int guard = 0;
        while (guard++ < 100000) {
            std::error_code encEc;
            av::Packet encPkt = aenc_.encode(encEc);
            if (encEc) break;
            if (!encPkt) break;
            if (writePkt(encPkt, outAStream_, aenc_.raw()->time_base,
                          aenc_.raw()->frame_size)) {
                ++writtenAPkts;
            }
        }
    }

    // 编码完成，进度打满
    if (durationKnown) {
        cout << String("进度: 100%", "Progress: 100%") << endl;
        callJavaSetProgress(EncodeState::Encoding, totalDurationUs / 1000, totalDurationUs / 1000, 100);
    }

    // ========== 写文件尾 ==========
    outFmtCtx_.writeTrailer(ec);
    // 兜底修正音视频流 duration（vEncNextPts/aEncNextPts 基于各自编码器 time_base）
    if (outVStream_.isValid() && venc_.isOpened()) {
        outVStream_.raw()->duration = av_rescale_q(vEncNextPts, venc_.raw()->time_base,
                                                     outVStream_.raw()->time_base);
    }
    if (outAStream_.isValid() && aenc_.isOpened()) {
        outAStream_.raw()->duration = av_rescale_q(aEncNextPts, {1, aenc_.sampleRate()},
                                                     outAStream_.raw()->time_base);
    }
    if (ec) {
        cout << String("写文件尾失败: ", "Failed to write file trailer: ") << ec.message() << endl;
        callJavaSetProgress(EncodeState::Failed);
    }

    cout << String("编码完成！写出视频包: ", "Encoding completed! Packets written - video: ")
         << writtenVPkts
         << String(", 音频包: ", ", audio: ") << writtenAPkts << endl;
    LOGD("编码完成: 输入包=%d, 视频包=%d, 音频包=%d",
         processedPkts, writtenVPkts, writtenAPkts);

    if (afifo) av_audio_fifo_free(afifo);
    if (filterGraph) avfilter_graph_free(&filterGraph);
    callJavaSetProgress(EncodeState::Done);
    return 0;
}

// ============================
// JNI 导出函数
// ============================

// 读取 nativeOpenFile 的探测结果（与全局 ffmpeg 实例状态无关，
// 即使 cppMain 正在编码也能正确返回当前选中文件的流信息）
extern "C" JNIEXPORT jboolean JNICALL
Java_com_kgmdecoder_app_Selecting_hasVideo(JNIEnv *env, jobject thiz) {
    return g_fileHasVideo.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jboolean JNICALL
Java_com_kgmdecoder_app_Selecting_hasAudio(JNIEnv *env, jobject thiz) {
    return g_fileHasAudio.load() ? JNI_TRUE : JNI_FALSE;
}

extern "C" JNIEXPORT jlong JNICALL
Java_com_kgmdecoder_app_Selecting_durationUs(JNIEnv *env, jobject thiz) {
    return g_fileDurationUs.load();
}

extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_releaseFFmpeg(JNIEnv *env, jobject thiz) {
    releaseGlobalFFmpeg();
}

// 根据编码组合推荐输出扩展名（纯逻辑，便于 JNI 包装）
static const char *suggestedExtensionFor(AVCodecID video_id, AVCodecID audio_id) {
    const bool has_video = video_id != AV_CODEC_ID_NONE;
    const bool has_audio = audio_id != AV_CODEC_ID_NONE;

    // 纯音频
    if (!has_video)
    {
        switch (audio_id)
        {
            case AV_CODEC_ID_MP3:      return "mp3";
            case AV_CODEC_ID_AAC:      return "m4a";
            case AV_CODEC_ID_FLAC:     return "flac";
            case AV_CODEC_ID_OPUS:
            case AV_CODEC_ID_VORBIS:   return "ogg";
            default:                   return "mkv";
        }
    }

    // 纯视频
    if (!has_audio)
    {
        switch (video_id)
        {
            case AV_CODEC_ID_H264:
            case AV_CODEC_ID_HEVC:
            case AV_CODEC_ID_AV1:      return "mp4";
            case AV_CODEC_ID_VP8:
            case AV_CODEC_ID_VP9:      return "webm";
            default:                   return "mkv";
        }
    }

    // 音视频都存在，优先 mp4：只放行 H264/HEVC/AV1 + AAC/MP3
    bool vid_ok_mp4 = (video_id == AV_CODEC_ID_H264 || video_id == AV_CODEC_ID_HEVC || video_id == AV_CODEC_ID_AV1);
    bool aud_ok_mp4 = (audio_id == AV_CODEC_ID_AAC || audio_id == AV_CODEC_ID_MP3);
    if (vid_ok_mp4 && aud_ok_mp4)
    {
        return "mp4";
    }

    // webm 组合 VP8/VP9 + Opus/Vorbis
    bool vid_ok_webm = (video_id == AV_CODEC_ID_VP8 || video_id == AV_CODEC_ID_VP9);
    bool aud_ok_webm = (audio_id == AV_CODEC_ID_OPUS || audio_id == AV_CODEC_ID_VORBIS);
    if (vid_ok_webm && aud_ok_webm)
    {
        return "webm";
    }

    // 其余全部兜底 mkv
    return "mkv";
}

extern "C" JNIEXPORT jstring JNICALL
Java_com_kgmdecoder_app_Selecting_getSuggestedExtension(JNIEnv *env, jobject) {
    if (!ffmpeg) return env->NewStringUTF("mkv");
    const char *ext = suggestedExtensionFor(ffmpeg->videoCodecId(), ffmpeg->audioCodecId());
    return env->NewStringUTF(ext);
}

void releaseGlobalFFmpeg() {
    if (ffmpeg) {
        delete ffmpeg;
        ffmpeg = nullptr;
    }
}
