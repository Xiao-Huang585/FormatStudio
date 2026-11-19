#pragma once
// ====== Android 开发包 ======
#include <android/log.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <jni.h>
#include <pthread.h>
// ====== C++ 标准头 ======
#include <chrono>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <sstream>
#include <iostream>
#include <streambuf>
// ====== 其他头文件 ======
#include "strings.h"
// ====== 配置宏 ======
#define ECHO true
#define LOG_TAG "NativeCallJava"
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

// ================= 前置声明：解决头文件内调用JNI函数依赖 =================
void callJavaShowText(JNIEnv *env, const char *text);

// ===================== 输出缓冲区 仅声明 =================
class AndroidOutBuf : public std::streambuf
{
private:
    JNIEnv* m_env;
    std::string m_buffer;
    static constexpr size_t BUF_SIZE = 1024;
    char m_buf[BUF_SIZE];
protected:
    int overflow(int c) override;
    int sync() override;
    void flush();
public:
    explicit AndroidOutBuf(JNIEnv* env);
};

// ===================== 输出流 仅声明 =================
class androidOutStream : public std::ostream
{
private:
    AndroidOutBuf m_buf;
public:
    explicit androidOutStream(JNIEnv* env);
    void format(const char* fmt, ...);
    void flush();
};

// ===================== 输入缓冲区 仅声明 =================
class AndroidInBuf : public std::streambuf
{
private:
    JNIEnv* m_env;
    std::string m_inputCache;
    char m_buf[512];
protected:
    int underflow() override;
public:
    explicit AndroidInBuf(JNIEnv* env);
};

// ===================== 输入流 仅声明 =================
class androidInStream : public std::istream
{
private:
    AndroidInBuf m_buf;
public:
    static std::string blockReadInput(JNIEnv* env);
    explicit androidInStream(JNIEnv* env);

    // 按回车/换行读取一整行，保留中间空格，不再以空格作为分隔符
    std::string readLine();

    // 让 operator>> 直接按行读取（行为与 readLine() 一致），
    // 这样代码里原本写 in >> str 的地方不需要改动就能读完整行。
    friend androidInStream& operator>>(androidInStream& is, std::string& str)
    {
        str = is.readLine();
        return is;
    }
};

// ====== 全局 JavaVM 指针 ======
extern JavaVM *g_javaVM;
extern jclass g_MainActivityClass;
extern jmethodID g_showTextMethodID;
extern jmethodID g_callJavaClearMethodID;
extern jmethodID g_getJavaInputMethodID;
extern jmethodID g_callJavaExitMethodID;
extern jmethodID g_showVideoViewMethodID;
extern jmethodID g_callJavaIsSurfaceClickedMethodID;
extern jmethodID g_callJavaControlPlayArrowVisibilityMethodID;
extern jmethodID g_callJavaSetETHintTextMethodID;
extern jmethodID g_callJavaSetPlayingStateMethodID;
extern jmethodID g_callJavaSetVideoSizeMethodID;
extern jmethodID g_callJavaGetLanguageID;
extern jmethodID g_callJavaSetProgressMethodID;
// ====== 线程相关 ======
extern std::mutex g_inputMutex;
extern std::condition_variable g_inputCv;
extern std::string g_inputData;
extern std::atomic<bool> g_inputReady;
extern std::atomic<bool> g_encodeCanceled;
extern std::string g_pendingFunction; // Selecting Activity 返回的功能名
// 空串表示不编码对应流
namespace enc_par {
extern std::string outputPath;
// 编码器参数(由 MainActivity 通过 passEncoderConfig传入)
extern std::string encoderVideoCodec;   // 视频编码器名，如 "libx264"
extern std::string encoderAudioCodec;   // 音频编码器名，如 "pcm_s16le"

// 压缩参数(由 MainActivity 通过 passCompressConfig 传入)
extern int compressLevel;               // 压缩等级 1~10（1体积最小,10体积较大）

// 截断参数(由 MainActivity 通过 passTrimConfig传入)
extern int64_t startTimeUs, endTimeUs;

// 亮度参数(由 MainActivity 通过 passBrightnessConfig传入)
extern int8_t brightness;
extern float gamma;                   // Gamma值, 越暗的地方越亮

// 元数据
extern char *title, *album, *artist, *albumArtist, *genre, *date, *language;

// 音频文件
extern char *audioPath;
} // namespace enc_par

// ====== 应用路径（由 MainActivity 通过 passAppPaths 传入，替代硬编码） ======
extern std::string g_externalStorageDir;  // /storage/emulated/0
extern std::string g_downloadDir;         // /storage/emulated/0/Download
extern std::string g_filesDir;            // /data/data/com.kgmdecoder.app/files
extern std::string g_cacheDir;            // /data/data/com.kgmdecoder.app/cache

// 当前选中文件的流信息（由 nativeOpenFile 独立探测，供 Selecting 查询）
// 独立于全局 ffmpeg 实例：nativeOpenFile 在主线程调用，
// 若 cppMain 线程正在编码，操作同一实例会引发数据竞争
extern std::atomic<bool> g_fileHasVideo;
extern std::atomic<bool> g_fileHasAudio;
extern std::atomic<int64_t> g_fileDurationUs; // 可能为AV_NOPTS_VALUE
// ====== 日志相关 ======
extern std::fstream g_log;
// ====== Surface 相关（YsPlayer 渲染用）======
extern ANativeWindow *g_nativeWindow;
extern std::mutex g_windowMutex;

// 向前声明主函数
void cppMain(jobject thiz);

extern "C" {
    // ====== Rust KGM 解密函数 ======
    int kgmDecodeFile(const char* inputPath, const char* outputPath);
    // ====== C++ NCM Dump 解密函数 ==
    int wrapper_ncm_convert(const char* ncm_path, const char* out_dir);
    [[maybe_unused]]const char* wrapper_get_version();
}

// KGM 解密状态码
enum class KuGou {
    Ok = 0,
    InputFileOpenFailed = -1,
    OutputFileOpenFailed = -2,
    DecodeFailed = -3,
    InvalidPath = -4,
    OutputExists = -5,
};

enum class NetEase {
    Ok = 0,
    OutputFileOpenFailed = -2,
    Others = -3,
};

enum class EncodeState {
    Preparing = 0,
    Encoding = 1,
    Finalizing = 2,
    Done = 3,
    Failed = 4
};


String to_string(KuGou k_);
String to_string(NetEase n_);


// 时分秒毫秒转换
std::array<int, 4> secondsToMicroseconds(int64_t microsecond);

// 检查空指针工具
inline bool checkAllPtrs();
template <typename T, typename... Args>
bool checkAllPtrs(T *ptr, Args...);

// 写入文件
bool writeAtLine(const std::string& path, size_t lineIndex, const std::string& newText);

// JNI 全局引用管理
bool initGlobalRefs(JNIEnv *env);
void releaseGlobalRefs(JNIEnv *env);
JNIEnv *getThreadJNIEnv();

// ============================
// Java 回调函数声明
// ============================
void callJavaExit();
void callJavaClear();
void callJavaShowVideoView(bool show);
bool callJavaIsSurfaceClicked();
void callJavaControlPlayArrowVisibility(bool visibility);
void callJavaSetETHintText(const String text);
void callJavaSetPlayingState(bool playing);
void callJavaSetVideoSize(int width, int height);
int callJavaGetLanguage();
void callJavaSetProgress(EncodeState state, jlong currentMs = -1, jlong totalMs = -1, int percent = -1);

// ============================
// Surface 管理函数
// ============================
void setNativeWindow(ANativeWindow *window);
ANativeWindow *getNativeWindow();
ANativeWindow *acquireNativeWindow();
void releaseAcquiredNativeWindow(ANativeWindow *window);
void releaseNativeWindow();

// ============================
// JNI 原生导出函数（修复nativeShowVideoView参数不匹配）
// ============================
jint JNI_OnLoad(JavaVM *vm, void *reserved);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_triggerCppToCallJava(JNIEnv *env, jobject thiz);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passInputToCpp(JNIEnv *env, jclass clazz, jstring jInput);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passEncoderConfig(JNIEnv *env, jobject thiz, jstring jOutputPath, jstring jVideoCodec, jstring jAudioCodec);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passCompressConfig(JNIEnv *env, jobject thiz, jstring jOutputPath, jint jlevel);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passCompressConfig(JNIEnv *env, jobject thiz, jstring jOutputPath, jint jPreset);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passTrimConfig(JNIEnv *env, jobject thiz, jstring jOutputPath, jlong startTimeUs, jlong endTimeUs);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passBrightnessConfig(JNIEnv *env, jobject thiz, jstring jOutputPath, jshort brightness, jfloat gamma);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passMetadataConfig(JNIEnv *env, jobject thiz,
                                                        jstring jOutputPath, jstring jTitle, jstring jAlbum,
                                                        jstring jArtist, jstring jAlbumArtist, jstring jGenre,
                                                        jstring jDate, jstring jLanguage
);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passExtraAudioConfig(JNIEnv *env, jobject thiz,
                                                          jstring outputPath, jstring audioPath);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passOutputPath(JNIEnv *env, jobject thiz,
                                                    jstring jOutputPath);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passCancelSignal(JNIEnv *env, jobject thiz);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_passAppPaths(JNIEnv *env, jobject thiz, jstring jExternalStorageDir, jstring jDownloadDir, jstring jFilesDir);
extern "C" JNIEXPORT jboolean JNICALL
Java_com_kgmdecoder_app_MainActivity_nativeOpenFile(JNIEnv *env, jobject thiz, jstring jPath);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_nativeSetSurface(JNIEnv *env, jobject thiz, jobject surface);
extern "C" JNIEXPORT void JNICALL
Java_com_kgmdecoder_app_MainActivity_nativeShowVideoView(JNIEnv *env, jobject thiz, jboolean show);
extern "C" JNIEXPORT jboolean JNICALL
Java_com_kgmdecoder_app_MainActivity_checkEnableExperimentalFunction(JNIEnv *env, jobject thiz);
extern "C" JNIEXPORT jstring JNICALL
Java_com_kgmdecoder_app_Selecting_getInputFileName(JNIEnv *env, jobject thiz);

// 标准换行兼容
using std::endl;