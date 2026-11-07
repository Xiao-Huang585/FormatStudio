# FormatStudio v26.11.07

## What's changed
1. New function `EncodeWithExtraAudio`(Video files only)
2. Progress bar when using encoding functions
3. Website link at Help layout
4. Refactor C++ `FFmpeg::openOutputWithxxx()`&`FFmpeg::encodeToFile()`function.
    > Existing `FFmpeg::openOutput()` opens output file by using functionName string and enc_par namespace

    > Existing `FFmpeg::encodeToFile()` opens output file by using nested struct `FFmpeg::EncodeOptions` as the only parameter 

## 更新内容
1. 新功能 `EncodeWithExtraAudio`(仅视频文件)
2. 当编码时显示进度条
3. 在Help界面提供项目网址
4. 重构C++层 `FFmpeg::openOutputWithxxx()`和`FFmpeg::encodeToFile()`函数
    > 现有的`FFmpeg::openOutput()` 通过传入功能名字符串和enc_par命名空间的参数实现打开输出文件

    > 现有的`FFmpeg::encodeToFile()` 通过FFmpeg的嵌套类`FFmpeg::EncodeOptions`设定参数并作为唯一传参