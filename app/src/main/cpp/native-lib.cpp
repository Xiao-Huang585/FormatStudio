// ============================================================
// native-lib.cpp
//
// 修改内容：
//   1. 在 getMediaInfo() 之后，如果文件包含视频流
//   2. 询问用户是否播放
//   3. 如果是，通过 YsFFmpegPlayer 播放视频
//
// ============================================================

#include "functions.h"
#include "FFmpeg.h"
#include "strings.h"
#include "YsPlayer/YsFFmpegPlayer.h"
#include "YsPlayer/YsCallJava.h"

#include <cstdio>   // rename / remove
#include <chrono>   // std::chrono::system_clock


// ====== 原生 FFmpeg 头文件（简单播放器用） ======
extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
#include <libavutil/time.h>
}

// 设为 0 用 playVideoSimple（不依赖 YsPlayer）
// 设为 1 用 playVideoWithYsPlayer（依赖 YsPlayer C++ 源码）
#define ENABLE_YSPLAYER true
const String defaultHint("请输入内容，按回车确认 >>", "Please provide the content >>");

// ============================================================
// Surface 点击轮询线程
//
// 问题：cin >> cmd 阻塞等待用户输入文字+回车，callJavaIsSurfaceClicked()
//       只在 cin 返回后才被检查，此时 300ms 早已超时。
//
// 解决：开独立线程每 50ms 轮询一次 callJavaIsSurfaceClicked()，
//       检测到点击立即切换暂停/恢复。
// ============================================================
static std::atomic<bool> g_videoPlaying{false};
static YsFFmpegPlayer *g_currentPlayer = nullptr;

static void *surfaceClickPollThread(void *ctx) {
    while (g_videoPlaying.load()) {
        if (callJavaIsSurfaceClicked()) {
            // 检测到点击，切换暂停/恢复
            if (g_currentPlayer && g_currentPlayer->ysPlayerConst) {
                if (g_currentPlayer->ysPlayerConst->pause) {
                    g_currentPlayer->resume();
                    callJavaControlPlayArrowVisibility(false);
                    LOGD("Surface 点击 → 恢复播放");
                } else {
                    g_currentPlayer->pause();
                    callJavaControlPlayArrowVisibility(true);
                    LOGD("Surface 点击 → 暂停播放");
                }
            }
        }
        // 50ms 轮询间隔
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return nullptr;
}

// ============================================================
// 简单视频播放器（不依赖 YsPlayer，使用原生 FFmpeg + ANativeWindow）
// ============================================================
#if !ENABLE_YSPLAYER
static void playVideoSimple(androidOutStream &cout, androidInStream &cin,
                            const std::string &path) {
    cout << "===== 开始播放 =====" << endl;
    cout << "文件: " << path << endl;

    AVFormatContext *fmtCtx = avformat_alloc_context();
    if (avformat_open_input(&fmtCtx, path.c_str(), nullptr, nullptr) != 0) {
        cout << "打开文件失败" << endl;
        return;
    }

    if (avformat_find_stream_info(fmtCtx, nullptr) < 0) {
        cout << "获取流信息失败" << endl;
        avformat_close_input(&fmtCtx);
        return;
    }

    int videoStreamIdx = -1;
    for (int i = 0; i < (int)fmtCtx->nb_streams; i++) {
        if (fmtCtx->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            videoStreamIdx = i;
            break;
        }
    }
    if (videoStreamIdx < 0) {
        cout << "未找到视频流" << endl;
        avformat_close_input(&fmtCtx);
        return;
    }

    AVCodecParameters *codecpar = fmtCtx->streams[videoStreamIdx]->codecpar;
    cout << "视频: " << codecpar->width << "x" << codecpar->height << endl;

    const AVCodec *codec = avcodec_find_decoder(codecpar->codec_id);
    if (!codec) {
        cout << "找不到解码器: " << avcodec_get_name(codecpar->codec_id) << endl;
        avformat_close_input(&fmtCtx);
        return;
    }

    AVCodecContext *codecCtx = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(codecCtx, codecpar);
    codecCtx->thread_count = 2;

    if (avcodec_open2(codecCtx, codec, nullptr) < 0) {
        cout << "打开解码器失败" << endl;
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);
        return;
    }

    // 显示 SurfaceView 并等待 Surface 创建
    callJavaShowVideoView(true);
    ANativeWindow *window = nullptr;
    for (int i = 0; i < 30; i++) {
        window = getNativeWindow();
        if (window) break;
        LOGD("等待 Surface 创建... (%d/30)", i + 1);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (!window) {
        cout << "Surface 创建超时！请重试" << endl;
        callJavaShowVideoView(false);
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);
        return;
    }

    int videoWidth = codecpar->width;
    int videoHeight = codecpar->height;
    ANativeWindow_setBuffersGeometry(window,
                                     videoWidth, videoHeight, WINDOW_FORMAT_RGBA_8888);

    SwsContext *swsCtx = sws_getContext(
            videoWidth, videoHeight, codecCtx->pix_fmt,
            videoWidth, videoHeight, AV_PIX_FMT_RGBA,
            SWS_BILINEAR, nullptr, nullptr, nullptr);

    if (!swsCtx) {
        cout << "初始化格式转换失败" << endl;
        callJavaShowVideoView(false);
        avcodec_free_context(&codecCtx);
        avformat_close_input(&fmtCtx);
        return;
    }

    AVFrame *frame = av_frame_alloc();
    AVFrame *rgbaFrame = av_frame_alloc();
    int rgbaBufSize = av_image_get_buffer_size(
            AV_PIX_FMT_RGBA, videoWidth, videoHeight, 1);
    uint8_t *rgbaBuffer = (uint8_t *)av_malloc(rgbaBufSize);
    av_image_fill_arrays(rgbaFrame->data, rgbaFrame->linesize,
                         rgbaBuffer, AV_PIX_FMT_RGBA, videoWidth, videoHeight, 1);

    AVRational timeBase = fmtCtx->streams[videoStreamIdx]->time_base;
    double frameDuration = 0;
    if (timeBase.den > 0 && timeBase.num > 0) {
        frameDuration = av_q2d(timeBase) * 1000.0;
    }

    cout << "帧率时间基: " << frameDuration << " ms/帧" << endl;
    cout << "播放中... 输入 stop 停止" << endl;
    cout.flush();

    AVPacket *pkt = av_packet_alloc();
    int64_t startTime = av_gettime_relative();
    int frameCount = 0;
    bool playing = true;

    while (playing) {
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            if (g_inputReady.load() && g_inputData == "stop") {
                playing = false;
                break;
            }
        }

        int ret = av_read_frame(fmtCtx, pkt);
        if (ret < 0) {
            cout << "播放结束" << endl;
            break;
        }

        if (pkt->stream_index != videoStreamIdx) {
            av_packet_unref(pkt);
            continue;
        }

        ret = avcodec_send_packet(codecCtx, pkt);
        if (ret < 0) {
            av_packet_unref(pkt);
            continue;
        }

        while (ret >= 0) {
            ret = avcodec_receive_frame(codecCtx, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) break;

            sws_scale(swsCtx,
                      frame->data, frame->linesize, 0, videoHeight,
                      rgbaFrame->data, rgbaFrame->linesize);

            ANativeWindow_Buffer windowBuffer;
            if (ANativeWindow_lock(window, &windowBuffer, nullptr) == 0) {
                uint8_t *dst = (uint8_t *)windowBuffer.bits;
                uint8_t *src = rgbaFrame->data[0];
                int dstStride = windowBuffer.stride * 4;
                int srcStride = rgbaFrame->linesize[0];

                for (int y = 0; y < videoHeight; y++) {
                    memcpy(dst + y * dstStride, src + y * srcStride,
                           (size_t)videoWidth * 4);
                }
                ANativeWindow_unlockAndPost(window);
            }

            frameCount++;

            if (frameDuration > 0) {
                int64_t elapsed = av_gettime_relative() - startTime;
                int64_t expected = (int64_t)(frameCount * frameDuration * 1000);
                if (elapsed < expected) {
                    av_usleep(expected - elapsed);
                }
            }
        }
        av_packet_unref(pkt);
    }

    av_packet_free(&pkt);
    sws_freeContext(swsCtx);
    av_free(rgbaBuffer);
    av_frame_free(&rgbaFrame);
    av_frame_free(&frame);
    avcodec_free_context(&codecCtx);
    avformat_close_input(&fmtCtx);

    callJavaShowVideoView(false);

    cout << "共渲染 " << frameCount << " 帧" << endl;
    cout.flush();
}
#endif

// ============================================================
// YsPlayer 播放器（匹配 YsFFmpegPlayer 实际 API）
//
// YsPlayer 的工作方式：
//   1. YsCallJava 持有 Java Activity 的 jobject
//   2. YsFFmpegPlayer 需要 YsCallJava* 作为构造参数
//   3. 解码后通过 YsCallJava 回调 Java 方法：
//      - onCallPrepare()     准备完成
//      - onCallYuvData()     YUV420P 数据（软解）
//      - onCallNV12Data()    NV12 数据（硬解）
//      - onCallProgress()    播放进度
//   4. Java 端接收 YUV 数据后用 OpenGL ES 渲染
//   5. 不需要 ANativeWindow，不直接渲染到 Surface
// ============================================================
#if ENABLE_YSPLAYER
static void playVideoWithYsPlayer(androidOutStream &cout, androidInStream &cin,
                                  const std::string &path, jobject activity, bool hasVideo, bool hasAudio) {
    cout << String("===== YsPlayer 播放 =====", "===== Play with YsPlayer =====") << endl;
    cout << String("文件: ", "Path: ") << path << endl;

    // 1. 创建 YsCallJava（需要 JavaVM、JNIEnv、Activity jobject）
    //    YsCallJava 的回调方法名对应 Java Activity 中的：
    //    onCallPrepare / onCallYuvData / onCallNV12Data / onCallProgress
    JNIEnv *env = getThreadJNIEnv();
    YsCallJava *callJava = new YsCallJava(g_javaVM, env, &activity);
    if (!callJava) {
        cout << "创建 YsCallJava 失败" << endl;
        return;
    }

    // 2. 创建 YsFFmpegPlayer（构造函数需要 YsCallJava*）
    YsFFmpegPlayer *player = new YsFFmpegPlayer(callJava);
    if (!player) {
        cout << String("创建 YsFFmpegPlayer 失败", "Failed to create player...") << endl;
        delete callJava;
        return;
    }

    // 3. 启用硬解
    player->enableMediaCodec(true);

    // 4. 显示 SurfaceView（Java 端的 GLSurfaceView 会接收 YUV 数据渲染）
    callJavaShowVideoView(hasVideo);

    // 5. 准备（内部创建解码线程，完成后回调 onCallPrepare）
    cout << String("正在准备...", "Preparing...") << endl;
    cout.flush();
    player->prepare(path.c_str());

    // 5.5 等待 prepare 完成
    // prepare() 只是启动了一个线程做初始化（创建 ysVideoPlayer/ysAudioPlayer）
    // 必须等它们创建完毕后才能调用 start()，否则空指针崩溃
    cout << String("等待初始化完成...", "Wait for init...") << endl;
    cout.flush();

    for (int i = 0; i < 100; i++) {  // 最多等 10 秒

        if ((player->ysVideoPlayer != nullptr) == hasVideo && (player->ysAudioPlayer != nullptr) == hasAudio) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if ((player->ysVideoPlayer != nullptr) != hasVideo || (player->ysAudioPlayer != nullptr) != hasAudio) {
        cout << String("初始化超时！可能是不支持的视频格式", "Initialization time out! Format is not support") << endl;
        cout.flush();
        player->release();
        delete player;
        callJavaShowVideoView(false);
        return;
    }

    // 6. 开始播放
    player->start();
    callJavaSetPlayingState(true);  // 禁用文件选择按钮，避免打断播放
    // 回调视频原始尺寸，Java 层据此自适应 SurfaceView 宽高比
    if (hasVideo && player->ysVideoPlayer && player->ysVideoPlayer->avCodecContext) {
        callJavaSetVideoSize(player->ysVideoPlayer->avCodecContext->width,
                              player->ysVideoPlayer->avCodecContext->height);
    }
    if (hasVideo) cout << String("播放中... 点击视频暂停/恢复，输入 stop 停止", "Playing...") << endl;
    else cout << String("播放中... 输入 stop 停止", "Playing...") << endl;
    cout.flush();

    // 点击轮询是否开启
    bool clickingThreadStarted = false;
    // 点击轮询线程
    pthread_t clickThread;

    // ============================================================
    // 7. 启动 Surface 点击轮询线程(在有视频流的情况下)
    //    cin >> cmd 会阻塞等待文字输入，无法及时响应点击事件
    //    所以开一个独立线程来轮询 callJavaIsSurfaceClicked()
    // ============================================================
    if (hasVideo) {
        g_currentPlayer = player;
        g_videoPlaying = true;
        pthread_create(&clickThread, nullptr, surfaceClickPollThread, nullptr);
        clickingThreadStarted = true;
    }
    // 设置输入框提示
    if (hasVideo) callJavaSetETHintText(String("输入\"stop\"退出, 点击屏幕可暂停/继续",
            "Input \"stop\" to exit, click screen to pause/continue"));
    else callJavaSetETHintText(String("输入\"stop\"退出",
            "Input \"stop\" to exit"));

    // 8. 等待用户输入命令
    while (true) {
        std::string cmd;
        cin >> cmd;

        if (cmd == "stop") {
            break;
        } else if (cmd == "pause") {
            player->pause();
            if (hasVideo) callJavaControlPlayArrowVisibility(true);
            cout << "已暂停" << endl;
        } else if (cmd == "resume") {
            player->resume();
            if (hasVideo) callJavaControlPlayArrowVisibility(false);
            cout << "已恢复" << endl;
        } else if (cmd[0] == '-') {
            try {
                double second = std::stod(cmd.substr(1));
                double seekSeconds = player->now() - second;
                player->seek(static_cast<int>(seekSeconds));
                cout << String("跳转到: ", "Jump to:") << seekSeconds << String(" 秒", "s") << endl;
            } catch (...) {
                cout << String("未知命令: ", "Unknown command: ") << cmd << endl;
            }
        }  else if (cmd[0] == '+') {
            try {
                double second = std::stod(cmd.substr(1));
                double seekSeconds = player->now() + second;
                player->seek(static_cast<int>(seekSeconds));
                cout << String("跳转到: ", "Jump to:") << seekSeconds << String(" 秒", "s") << endl;
            } catch (...) {
                cout << String("未知命令: ", "Unknown command: ") << cmd << endl;
            }
        } else {
            // seek 参数是秒（不是毫秒）
            try {
                int seekSeconds = std::stoi(cmd);
                player->seek(seekSeconds);
                cout << String("跳转到: ", "Jump to:") << seekSeconds << String(" 秒", "s") << endl;
            } catch (...) {
                cout << String("未知命令: ", "Unknown command: ") << cmd << endl;
            }
        }
        cout.flush();
    }

    callJavaSetPlayingState(false);  // 恢复文件选择按钮
    callJavaSetETHintText(defaultHint);
    if (hasVideo) callJavaControlPlayArrowVisibility(false);
    // 9. 停止点击轮询线程(仅视频)
    if (hasVideo) {
        g_videoPlaying = false;
        pthread_join(clickThread, nullptr);
        g_currentPlayer = nullptr;
    }

    // 10. 释放（注意是 release() 不是 stop()）
    player->release();
    delete player;

    // YsFFmpegPlayer::release() 内部会 delete callJava
    // 如果 release 已删除 callJava，这里不要重复 delete
    // 安全起见只 delete player，让 player 的析构管理 callJava

    if (hasVideo) callJavaShowVideoView(false);

    cout << String("播放器已释放", "Player is released") << endl;
    cout.flush();
}
#endif

// ============================================================
// 播放视频入口
// ============================================================
static void playVideo(androidOutStream &cout, androidInStream &cin,
                      const std::string &path, jobject activity, bool hasVideo, bool hasAudio) {
#if ENABLE_YSPLAYER
    playVideoWithYsPlayer(cout, cin, path, activity, hasVideo, hasAudio);
#else
    playVideoSimple(cout, cin, path);
#endif
}

// ============================================================
// KGM 解密
// ============================================================
static void decryptKGMFile(JNIEnv *env, const std::string &inputPath,
                           androidOutStream &cout, androidInStream &cin,
                           size_t dot) {
    cout << String("===== KGM解密模式 =====", "===== Decoding KGM =====") << endl;
    std::string outPath;
    outPath = inputPath.substr(0, dot + 1);
    outPath += "mp3";
    cout << String("输出: ", "Output: ") << outPath << endl;

    KuGou code = (KuGou)kgmDecodeFile(inputPath.c_str(), outPath.c_str());
    if (code == KuGou::Ok) {
        cout << String("解密成功! 输出到: ", "Decode success! path: ") << outPath << endl;
    } else {
        cout << String("解密失败! 因为: ", "Decode failed! Because: ") << to_string(code) << endl;
    }
    cout << "三秒后自动退出..." << endl;
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));
}

// ============================================================
// NCM 解密
// ============================================================
static void decryptNCMFile(JNIEnv *env, const std::string &inputPath,
                           androidOutStream &cout, androidInStream &cin) {
    cout << String("===== NCM解密模式 =====", "===== Decoding NCM =====") << endl;
    size_t slash = std::string::npos;
    std::string outDir;
    slash = inputPath.find_last_of('/');
    if (slash == std::string::npos) {
        cout << String("解密失败! 因为: 不可使用的路径", "Decode failed! Because: invalid path") << endl;
    } else {
        outDir = inputPath.substr(0, slash + 1);
        NetEase code = (NetEase)wrapper_ncm_convert(inputPath.c_str(), outDir.c_str());
        if (code == NetEase::Ok) {
            cout << String("解密成功! 输出到目录: ", "Decode success! directory: ") << outDir << endl;
        } else {
            cout << String("解密失败! 因为: ", "Decode failed! Because: ") << to_string(code) << endl;
        }
    }
    cout << "三秒后自动退出..." << endl;
    std::this_thread::sleep_for(std::chrono::milliseconds(3000));
}

// ============================================================
// 主逻辑
// ============================================================
void cppMain(jobject thiz) {
    JNIEnv *env = getThreadJNIEnv();
    androidInStream cin(env);
    androidOutStream cout(env);
    if (!ffmpeg) ffmpeg = new FFmpeg(cout, cin);
    g_languageCode = callJavaGetLanguage();

    g_log.open(g_filesDir + "/log.txt");
    g_log << "C++ I/O is ready..." << std::endl;

    // 检测可用的 FFmpeg 编/解码器
    const AVCodec *codec = nullptr;
    void *iter = nullptr;

    LOGD("===== FFmpeg 可用编码器列表 =====");
    iter = nullptr;
    while ((codec = av_codec_iterate(&iter)))
    {
        if (av_codec_is_encoder(codec))
        {
            const char *type_str;
            if (codec->type == AVMEDIA_TYPE_VIDEO)
                type_str = "VIDEO";
            else if (codec->type == AVMEDIA_TYPE_AUDIO)
                type_str = "AUDIO";
            else if (codec->type == AVMEDIA_TYPE_SUBTITLE)
                type_str = "SUBTITLE";
            else
                type_str = "OTHER";

            LOGD("[ENC][%s] name: %-20s longname: %s",
                   type_str, codec->name, codec->long_name);
        }
    }

    LOGD("===== FFmpeg 可用解码器列表 =====");
    iter = nullptr;
    while ((codec = av_codec_iterate(&iter)))
    {
        if (av_codec_is_decoder(codec))
        {
            const char *type_str;
            if (codec->type == AVMEDIA_TYPE_VIDEO)
                type_str = "VIDEO";
            else if (codec->type == AVMEDIA_TYPE_AUDIO)
                type_str = "AUDIO";
            else if (codec->type == AVMEDIA_TYPE_SUBTITLE)
                type_str = "SUBTITLE";
            else
                type_str = "OTHER";

            LOGD("[DEC][%s] name: %-20s longname: %s",
                   type_str, codec->name, codec->long_name);
        }
    }

    cout << "FormatStudio Version v" << APP_VERSION << ";" <<
    String("作者: Huang", "Author: Huang");
    cout.flush();

    while (true) {
        callJavaShowText(env, "---------------------");
        cout << String("支持类型: ", "Supported type: ") << "mp3 wav mp4 avi kgm(kgm.flac)";
        cout << String("请输入文件路径", "Please input file path.");
        cout.flush();

        std::string input;
        cin >> input;

        if (input.empty()) {
            continue;   // 空输入，重新等待
        }

        // 新命令到达：清空上一轮输出，开始新一轮
        // （不能用 "输入任意键继续" 等待输入，否则会吞掉下一次 Selecting 传来的命令）
        callJavaClear();

        if (input == "exit") {
            callJavaExit();
            return;
        }
        if (input == "clear") {
            continue;   // 控制台已在上面清空
        }

        // 从全局变量读取功能名（passInputToCpp 已拆分）
        std::string functionName;
        {
            std::lock_guard<std::mutex> lock(g_inputMutex);
            functionName = g_pendingFunction;
            g_pendingFunction.clear();
        }

        std::string fullPath =
                (input[0] == '/') ? input : g_externalStorageDir + "/" + input;
        cout << String("访问文件: ", "Access path: ") << fullPath << endl;
        if (!functionName.empty()) {
            cout << String("功能: ", "Function: ") << functionName << endl;
        }
        cout.flush();

        std::ifstream test(fullPath);
        if (!test.is_open()) {
            cout << String("文件不存在", "File don't exist") << endl;
            cout << String("三秒钟后继续...", "Program will continue in 3 seconds...") << endl;
            std::this_thread::sleep_for(std::chrono::milliseconds(3000));
            callJavaClear();
            continue;
        }
        test.close();

        size_t dot = fullPath.find_last_of('.');
        size_t secondDot = fullPath.find_last_of('.', dot - 1);
        std::string ext = dot == std::string::npos ? "" : fullPath.substr(dot);
        std::string secondExt = secondDot == std::string::npos ? "" : fullPath.substr(secondDot);

        // KGM/NCM 加密文件：C++ 侧直接解密，sleep 3 秒后进入下一次主循环
        if (ext == ".kgm") {
            decryptKGMFile(env, fullPath, cout, cin, dot);
            callJavaClear();
            continue;
        } else if (secondExt == ".kgm.flac") {
            decryptKGMFile(env, fullPath, cout, cin, secondDot);
            callJavaClear();
            continue;
        } else if (ext == ".ncm") {
            decryptNCMFile(env, fullPath, cout, cin);
            callJavaClear();
            continue;
        }

        // 普通文件：走 openInput + 功能分发
        {
            int openRet = ffmpeg->openInput(fullPath.c_str());
            LOGD("openInput 返回: %d", openRet);
            if (openRet == 0) {
                ffmpeg->getMediaInfo();
                LOGD("解析完成");

                // 功能名分发
                if (functionName == "GetMediaInfo") {
                    // 媒体信息已输出，直接回主循环等待下一条命令
                    // （结果保留在控制台，下一条命令到达时主循环会自动清空）
                    continue;
                }

                // 输入输出路径相同时，先编码到 cache 目录，完成后再移回原路径
                bool needMoveBack = false;
                std::string originalOutputPath;

                if (!enc_par::outputPath.empty() && fullPath == enc_par::outputPath) {
                    needMoveBack = true;
                    originalOutputPath = enc_par::outputPath;
                    // 提取文件名
                    size_t slashPos = enc_par::outputPath.find_last_of('/');
                    std::string fileName = (slashPos == std::string::npos)
                            ? enc_par::outputPath
                            : enc_par::outputPath.substr(slashPos + 1);
                    // 临时路径：cacheDir/.tmp_<时间戳>_<文件名>
                    auto now = std::chrono::system_clock::now().time_since_epoch().count();
                    enc_par::outputPath = g_cacheDir + "/.tmp_" + std::to_string(now) + "_" + fileName;
                    LOGD("输入输出路径相同，临时输出到: %s", enc_par::outputPath.c_str());
                    cout.flush();
                }

                // 编码收尾：输入输出路径相同时，将临时文件移回原路径（成功）或删除（失败）
                auto finalizeOutput = [&](int encRet) {
                    if (needMoveBack) {
                        if (encRet == 0) {
                            if (rename(enc_par::outputPath.c_str(), originalOutputPath.c_str()) == 0) {
                                LOGD("已将临时文件移回: %s", originalOutputPath.c_str());
                            } else {
                                cout << String("警告: 无法将临时文件移回原路径，临时文件保留在缓存目录",
                                               "Warning: failed to move temp file back, kept in cache") << endl;
                            }
                        } else {
                            remove(enc_par::outputPath.c_str());
                            LOGD("编码失败，已删除临时文件: %s", enc_par::outputPath.c_str());
                        }
                    }
                };

                if (functionName == "EncodeWithOtherEncoders") {
                    cout << String("===== 开始编码 =====", "===== Start encoding =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout << String("视频编码器: ", "Video encoder: ")
                         << (enc_par::encoderVideoCodec.empty()
                             ? String("无", "(none)") : String(enc_par::encoderVideoCodec.c_str(), enc_par::encoderVideoCodec.c_str())) << endl;
                    cout << String("音频编码器: ", "Audio encoder: ")
                         << (enc_par::encoderAudioCodec.empty()
                             ? String("无", "(none)") : String(enc_par::encoderAudioCodec.c_str(), enc_par::encoderAudioCodec.c_str())) << endl;
                    cout.flush();

                    // 第二步：初始化输出（编码器名/输出路径等参数全部由 enc_par 提供）
                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("输出初始化失败，错误码: ", "Output init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    // 第三步：执行纯编码循环，写出文件
                    int encRet = ffmpeg->encodeToFile();

                    if (encRet == 0) {
                        cout << String("编码完成！", "Encoding finished!") << endl;
                    } else {
                        cout << String("编码失败，错误码: ", "Encoding failed, error code: ")
                             << encRet << endl;
                    }
                    finalizeOutput(encRet);
                    cout.flush();

                    // 结果保留在控制台，下一条命令到达时主循环会自动清空
                    // （不再等待"任意键"，否则会吞掉下一次 Selecting 的编码命令）
                    continue;
                }

                if (functionName == "EncodeWithRemux") {
                    cout << String("===== 开始重封装 =====", "===== Start remux =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("输出路径为空, 取消重封装", "Remux output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("重封装输出初始化失败, 错误码: ", "Remux output init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    int encRet = ffmpeg->encodeToFile();

                    if (encRet == 0) {
                        cout << String("重封装完成! ", "Remux completed! ") << endl;
                    } else {
                        cout << String("重封装失败, 错误码: ", "Remux failed, error code: ")
                             << encRet << endl;
                    }
                    finalizeOutput(encRet);
                    cout.flush();

                    continue;
                }

                if (functionName == "EncodeWithCompress") {
                    cout << String("===== 开始压缩 =====", "===== Start compressing =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout << String("压缩等级: ", "Compress level: ") << enc_par::compressLevel
                         << " (1=最小体积, 10=较大体积)" << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("压缩输出路径为空，取消压缩", "Compress output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    // 第一步：初始化输出（压缩等级由 enc_par::compressLevel 提供）
                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("压缩输出初始化失败，错误码: ", "Compress output init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    // 第二步：执行纯编码循环，写出压缩文件
                    int encRet = ffmpeg->encodeToFile();

                    if (encRet == 0) {
                        cout << String("压缩完成！", "Compressing finished!") << endl;
                    } else {
                        cout << String("压缩失败，错误码: ", "Compressing failed, error code: ")
                             << encRet << endl;
                    }
                    finalizeOutput(encRet);
                    cout.flush();

                    // 结果保留在控制台，下一条命令到达时主循环会自动清空
                    continue;
                }

                if (functionName == "EncodeWithTrim") {
                    cout << String("===== 开始截取 =====", "===== Start trim =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout << String("截取时间: ", "Time: ") <<
                         static_cast<double>(enc_par::startTimeUs / AV_TIME_BASE) << "s~" <<
                         static_cast<double>(enc_par::endTimeUs / AV_TIME_BASE) << "s" << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("输出路径为空, 取消截取", "Trim output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    // getDuration() 返回 optional，先取值再比较；边界与 passTrimConfig 统一用 >=
                    auto durOpt = ffmpeg->getDuration();
                    int64_t durationUs = durOpt.has_value() ? (int64_t)*durOpt : (int64_t)0x7FFFFFFFFFFFFFFFLL;
                    if (enc_par::startTimeUs < 0 || enc_par::startTimeUs >= durationUs ||
                        enc_par::endTimeUs < enc_par::startTimeUs) {
                        cout << String("非法的截取时间, 取消截取", "Illegal trim time, canceled") << endl;
                        continue;
                    }

                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("截取输出初始化失败，错误码: ", "Trim output init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    FFmpeg::EncodeOptions opts;
                    opts.startTimeUs = (uint64_t)enc_par::startTimeUs;
                    opts.endTimeUs = (uint64_t)enc_par::endTimeUs;
                    int encRet = ffmpeg->encodeToFile(opts);
                    if (encRet == 0) {
                        cout << String("截取完成！", "Trim finished!") << endl;
                    } else {
                        cout << String("截取失败，错误码: ", "Trim failed, error code: ")
                             << encRet << endl;
                    }
                    finalizeOutput(encRet);
                    cout.flush();

                    // 结果保留在控制台，下一条命令到达时主循环会自动清空
                    continue;
                }

                if (functionName == "EncodeWithBrightness") {
                    cout << String("===== 开始亮度编码 =====", "===== Start brightness encoding =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout << String("亮度参数: ", "Brightness: ") << (int)enc_par::brightness << endl;
                    cout << String("Gamma参数: ", "Gamma: ") << enc_par::gamma << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("输出路径为空, 取消编码", "Output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    if (!ffmpeg->hasVideo()) {
                        cout << String("没有视频流, 亮度调整仅对视频有效, 取消编码",
                                       "No video stream, brightness only applies to video, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("亮度输出初始化失败，错误码: ", "Brightness output init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    FFmpeg::EncodeOptions opts;
                    opts.brightness = enc_par::brightness;
                    opts.gamma = enc_par::gamma;
                    int encRet = ffmpeg->encodeToFile(opts);
                    if (encRet == 0) {
                        cout << String("亮度编码完成！", "Brightness encoding finished!") << endl;
                    } else {
                        cout << String("亮度编码失败，错误码: ", "Brightness encoding failed, error code: ")
                             << encRet << endl;
                    }
                    finalizeOutput(encRet);
                    cout.flush();

                    // 结果保留在控制台，下一条命令到达时主循环会自动清空
                    continue;
                }

                if (functionName == "EncodeWithMetadata") {
                    cout << String("===== 开始元数据编码 =====", "===== Start metadata encoding =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout << String("标题: ", "Title: ") << enc_par::title << endl;
                    cout << String("专辑: ", "Album: ") << enc_par::album << endl;
                    cout << String("艺术家: ", "Artist: ") << enc_par::artist << endl;
                    cout << String("专辑艺术家: ", "Album artist: ") << enc_par::albumArtist << endl;
                    cout << String("流派: ", "Genre: ") << enc_par::genre << endl;
                    cout << String("日期: ", "Date: ") << enc_par::date << endl;
                    cout << String("语言: ", "Language: ") << enc_par::language << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("输出路径为空, 取消编码", "Output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    ffmpeg->addMetadata("title", enc_par::title);
                    ffmpeg->addMetadata("artist", enc_par::artist);
                    ffmpeg->addMetadata("album", enc_par::album);
                    ffmpeg->addMetadata("date", enc_par::date);
                    ffmpeg->addMetadata("language", enc_par::language);
                    ffmpeg->addMetadata("album_artist", enc_par::albumArtist);
                    ffmpeg->addMetadata("genre", enc_par::genre);

                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("元数据输出初始化失败，错误码: ", "Metadata output init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    int encRet = ffmpeg->encodeToFile();
                    if (encRet == 0) {
                        cout << String("元数据编码完成！", "Metadata encoding finished!") << endl;
                    } else {
                        cout << String("元数据编码失败，错误码: ", "Metadata encoding failed, error code: ")
                             << encRet << endl;
                    }
                    finalizeOutput(encRet);
                    cout.flush();

                    // 结果保留在控制台，下一条命令到达时主循环会自动清空
                    continue;
                }

                if (functionName == "EncodeWithClearMetadata") {
                    cout << String("===== 开始清空元数据 =====", "Start clear metadata =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("输出路径为空, 取消编码", "Output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    int initRet = ffmpeg->openOutput("EncodeWithMetadata");
                    if (initRet != 0) {
                        cout << String("元数据清空输出初始化失败，错误码: ", "Clear metadata output init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    int encRet = ffmpeg->encodeToFile();
                    if (encRet == 0) {
                        cout << String("元数据清空编码完成！", "Clear metadata encoding finished!") << endl;
                    } else {
                        cout << String("元数据清空编码失败，错误码: ", "Clear metadata encoding failed, error code: ")
                             << encRet << endl;
                    }
                    finalizeOutput(encRet);
                    cout.flush();

                    // 结果保留在控制台，下一条命令到达时主循环会自动清空
                    continue;
                }

                if (functionName == "EncodeWithExtraAudio" && (ffmpeg->hasVideo())) {
                    cout << String("===== 开始外部音频编码 =====", "===== Start extra audio encoding =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout << String("外部音频路径: ", "Extra audio file path: ") << enc_par::audioPath << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("输出路径为空, 取消编码", "Output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("外部音频输出初始化失败, 错误码: ", "Extra audio init failed, error code: ")
                             << initRet << endl;
                        cout.flush();
                        continue;
                    }

                    FFmpeg::EncodeOptions opts;
                    opts.extraAudioFile = true;
                    int encRet = ffmpeg->encodeToFile(opts);
                    if (encRet == 0) {
                        cout << String("外部音频编码完成! ", "Extra audio encoding finished!") << endl;
                    } else {
                        cout << String("外部音频编码失败, 错误码: ", "Extra audio encoding failed, error code: ")
                             << encRet << endl;
                    }

                    finalizeOutput(encRet);
                    cout.flush();

                    // 结果保留在控制台，下一条命令到达时主循环会自动清空
                    continue;
                }

                if (functionName == "EncodeWithExtractAudio") {
                    cout << String("===== 开始提取音频 =====", "===== Start extracting audio =====") << endl;
                    cout << String("输出路径: ", "Output path: ") << enc_par::outputPath << endl;
                    cout.flush();

                    if (enc_par::outputPath.empty()) {
                        cout << String("输出路径为空, 取消提取", "Output path is empty, canceled") << endl;
                        cout.flush();
                        continue;
                    }

                    int initRet = ffmpeg->openOutput(functionName);
                    if (initRet != 0) {
                        cout << String("输出初始化失败, 错误码: ", "Output init failed, error code: ")
                             << initRet << endl;
                        finalizeOutput(initRet);
                        cout.flush();
                        continue;
                    }

                    int encRet = ffmpeg->encodeToFile();
                    finalizeOutput(encRet);
                    cout.flush();
                    continue;
                }

                if (functionName == "PlayVideo" && (ffmpeg->hasVideo() || ffmpeg->hasAudio())) {
                    callJavaClear();
                    bool hasAudio = ffmpeg->hasAudio(), hasVideo = ffmpeg->hasVideo();
                    ffmpeg->close();

                    cout << String("开始播放...", "Playback starts...") << endl;
                    cout.flush();
                    playVideo(cout, cin, fullPath, thiz, hasVideo, hasAudio);

                    cout << String("\n播放完毕。", "\nPlayback is over.") << endl;
                    cout.flush();
                    continue;
                }

                // 无功能名 → 手动交互
                if (ffmpeg->hasVideo() || ffmpeg->hasAudio()) {
                    cout << String("\n检测到视频流！", "There is video stream here.") << endl;
                    cout << String("输入 play 播放视频，输入其他跳过", "Input \"play\" play video or jump.") << endl;
                    cout.flush();

                    std::string cmd;
                    cin >> cmd;

                    if (cmd == "play") {
                        bool hasVideo = ffmpeg->hasVideo(), hasAudio = ffmpeg->hasAudio();
                        ffmpeg->close();
                        callJavaClear();

                        cout << String("开始播放...", "Playback starts...") << endl;
                        cout.flush();
                        playVideo(cout, cin, fullPath, thiz, hasVideo, hasAudio);

                        cout << String("\n播放完毕，输入任意键继续...", "\nPlayback is over, press any key to continue") << endl;
                        cout.flush();
                        std::string dummy;
                        cin >> dummy;
                        callJavaClear();
                        continue;
                    }
                }

                cout << String("在缓冲区输入任意键回车...", "Press enter")<< endl;
                cout.flush();

                std::string dummy;
                cin >> dummy;
            } else {
                cout << String("打开文件失败，错误码: ", "Can not open files, error code: ") << openRet << endl;
            }
            callJavaClear();
            continue;
        }
        callJavaClear();
    }
}