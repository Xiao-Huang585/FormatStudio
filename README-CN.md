# FormatStudio

一个 Android JNI 项目，最初用于解密酷狗 `.kgm` 加密音频，现已扩展为集音视频信息解析、FFmpeg 重编码与编辑、视频播放于一体的多功能工具。

[English](README.md)

## 功能

### 解密

- `.kgm` / `.kgm.flac` 文件解密 → MP3（由 `libkgm_decoder.so` 完成）
- `.ncm` 文件解密 → MP3 / FLAC（由 `libncm_dump.so` 完成）

### 信息解析与播放

- 音视频媒体信息解析——容器、音视频编码器、分辨率、码率、时长、采样率、声道、元数据、封面
- 视频 / 音频播放，基于 FFmpeg + ANativeWindow 直接渲染（横竖屏自适应、全屏切换、点按显示控制）

### 重编码与编辑（FFmpeg）

- **指定编码器重编码**——按名称选择视频 / 音频编码器，可设置码率、preset、帧率和采样率
- **重封装（Remux）**——不重新编码，仅更换封装格式（快速、无损）
- **压缩**——在源参数基础上提供 1~10 级压缩
- **截取**——按时间范围裁切片段
- **亮度 / Gamma**——编码同时调整亮度与伽马
- **元数据**——写入标题 / 艺术家 / 专辑 / 专辑艺术家 / 流派 / 日期 / 语言标签
- **分离音频**——从视频文件中提取音频流并单独输出
- **替换音频**——用外部音频文件作为音轨重新编码视频

### 界面

- 控制台风格主界面，带实时进度条与取消按钮
- 功能选择页，每个功能有独立的参数面板
- Material 3 主题，深色 / 浅色自动适配
- 中英双语，支持按应用设置语言（Android 13+）

## 系统要求

- Android Studio Hedgehog / Iguana 或更高版本
- Android SDK 26+（`minSdk 26`，`targetSdk 34`）
- JDK 17
- C++23 标准（CMake 3.22.1）
- 仅支持 `arm64-v8a` 架构（暂不兼容 32 位）

## 构建步骤

1. `git clone` 本仓库
2. 用 Android Studio 打开项目根目录
3. 等待 Gradle Sync 完成
4. 点击 Build → Make Project

> **注意**：本项目需要预编译的 FFmpeg 静态库与预编译 `.so` 库。请确保 `app/src/main/cpp/libs/arm64-v8a/` 下包含所需的 `.a` 文件、`app/src/main/jniLibs/arm64-v8a/` 下包含所需的 `.so` 文件。

## 项目结构

```
app/src/main/
├── cpp/                          # C++ 原生代码
│   ├── 3rdparty/avcpp/           # avcpp（FFmpeg C++ 封装）
│   ├── YsPlayer/                 # YsPlayer 播放引擎（C++）
│   ├── include/                  # FFmpeg / OpenSSL / x264 / x265 / lame 头文件
│   ├── libs/arm64-v8a/           # 预编译第三方静态库（.a）
│   ├── FFmpeg.cpp / .h           # FFmpeg 编解码封装层
│   ├── native-lib.cpp            # JNI 主入口（命令分发）
│   ├── functions.cpp / .h        # JNI 桥接函数与 enc_par 参数存储
│   ├── help.cpp                  # 帮助界面的 JNI 函数
│   └── strings.cpp / .h          # C++ 侧多语言字符串实现
├── java/com/kgmdecoder/app/      # Java 源码
│   ├── MainActivity.java         # 主界面（控制台 + 视频播放 + JNI 回调）
│   ├── Selecting.java            # 功能选择页与参数面板
│   ├── Help.java                 # 帮助页
│   ├── FilePickerButton.java     # SAF 文件选择器辅助类
│   └── YsPlayer*.java            # 播放视图、EGL 与着色器辅助类
├── jniLibs/arm64-v8a/            # 预编译 .so 库
├── res/                          # 资源文件（布局、颜色、图标）
└── AndroidManifest.xml           # 应用清单
```

## 技术栈

| 组件     | 技术                                               |
| -------- | ---------------------------------------------------|
| 语言     | Java 17 + C++23 (JNI)                              |
| 媒体处理 | FFmpeg（GPL 构建），包括 lame、x264、x265          |
| C++ 封装 | avcpp (BSD-3)                                      |
| 视频播放 | YsPlayer (Apache-2.0)                              |
| 渲染     | ANativeWindow + OpenGL ES                          |
| 构建     | Gradle + CMake                                     |
| UI       | 原生 Android View、ConstraintLayout、Material 3    |

> 完整支持的编码器清单见 [`支持的编码器.txt`](支持的编码器.txt)。

## 签名

- 本仓库不提供签名密钥
- 构建时请自行创建 keystore

## 第三方库及许可证

本项目使用了以下第三方库，请查阅 [THIRD_PARTY_NOTICES-CN.md](THIRD_PARTY_NOTICES-CN.md) 了解完整的许可证信息。

| 库                | 许可证                          | 说明                                          |
| ----------------- | ------------------------------- | ----------------------------------------------|
| FFmpeg            | GPL-2.0+ / GPL-3.0+（整体作品） | 静态链接，启用了 GPL 组件（libx264、libx265） |
| avcpp             | BSD-3-Clause                    | FFmpeg C++ 封装                               |
| YsPlayer          | Apache-2.0                      | 视频播放器                                    |
| OpenSSL           | Apache-2.0                      | 加密支持                                      |
| kugou-kgm-decoder | 反 996 License v1.0             | 生成 `libkgm_decoder.so` 用于解密 `.kgm`文件  |
| ncmdump           | MIT                             | 生成 `libncm_dump.so` 用于解密 `.ncm`文件     |
| TagLib (libtag)   | LGPL-2.1-or-later               | 音频元数据读取，`libncm_dump.so` 的依赖       |

## 许可证

由于本项目以 **静态链接（`.a`）** 方式使用了启用 `--enable-gpl`、`--enable-libx264` 和 `--enable-libx265` 构建的 FFmpeg，所形成的整体作品必须按 GNU 通用公共许可证（GPL）分发。本项目源代码因此按 **GPL-3.0-or-later** 发布。详见 [LICENSE](LICENSE)。

第三方库各自的许可证仍需单独遵守。
