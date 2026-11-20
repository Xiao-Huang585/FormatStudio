package com.kgmdecoder.app;

import java.util.function.Consumer;
import java.util.function.IntConsumer;

import android.app.Activity;
import android.content.Intent;
import android.os.Bundle;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.EditorInfo;
import android.view.animation.AccelerateInterpolator;
import android.view.animation.DecelerateInterpolator;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.ImageButton;
import android.widget.LinearLayout;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import androidx.activity.ComponentActivity;

import com.google.android.material.tabs.TabLayout;

enum FunctionWindow {
    CLEAR_METADATA, REMUX, EXTRACT_AUDIO, EXTRA_AUDIO, METADATA, BRIGHTNESS,
    TRIM, COMPRESS, ENCODER, NONE
}

public class Selecting extends ComponentActivity {
    private ImageButton backButton;
    private Button showMediaInfoBtn;
    private Button playVideoBtn;
    private Button encodeWithExtractAudioBtn;
    private Button encodeWithOtherEncoderBtn;
    private Button encodeWithCompressBtn;
    private Button encodeWithTrimBtn;
    private Button encodeWithBrightnessBtn;
    private Button encodeWithMetadataBtn;
    private Button encodeWithExtraAudioBtn;

    // 外壳控件(在主selecting.xml，可以onCreate直接find)
    private View parametersWindow;
    private ImageButton backArrow;
    private Button btnConfirmEncode;
    private FrameLayout contentPlaceholder;
    private TextView tvParametersTitle;

    // 切换"重新编码"和"修改封装格式"的Tab
    private TabLayout paramTabs;

    // 状态变量，保存选择的编码配置
    private String selectedVideoCodec = "";
    private String selectedAudioCodec = "";
    private String selectedRemuxer    = "";

    // 流信息（由 native hasVideo()/hasAudio() 提供）
    private boolean fileHasVideo = false;
    private boolean fileHasAudio = false;
    private boolean remuxMode = false;
    private boolean clearMetadataMode = false;
    // 本次打开窗口是否已经初始化过重封装格式下拉框
    private boolean remuxInited = false;

    // 保存当前已经加载的子view，供确认按钮读取控件
    private View currentSubView = null;

    // 目前使用的函数窗口类型
    FunctionWindow window = FunctionWindow.NONE;

    // 输入文件路径(由 MainActivity 通过 Intent 传入)
    private String inputFilePath = "";

    // 参数窗口动画状态，防止动画期间重复触发
    private boolean isParamAnimating = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        setContentView(R.layout.selecting);

        // 接收 MainActivity 传入的输入文件路径
        inputFilePath = getIntent().getStringExtra("InputPath");
        if (inputFilePath == null) inputFilePath = "";

        backButton = findViewById(R.id.btnBack);
        showMediaInfoBtn = findViewById(R.id.ShowMediaInfo);
        playVideoBtn = findViewById(R.id.PlayVideo);
        encodeWithExtractAudioBtn = findViewById(R.id.EncodeWithExtractAudio);
        encodeWithOtherEncoderBtn = findViewById(R.id.EncodeWithOtherEncoders);
        encodeWithCompressBtn = findViewById(R.id.EncodeWithCompress);
        encodeWithTrimBtn = findViewById(R.id.EncodeWithTrim);
        encodeWithBrightnessBtn = findViewById(R.id.EncodeWithBrightness);
        encodeWithMetadataBtn = findViewById(R.id.EncodeWithMetadata);
        encodeWithExtraAudioBtn = findViewById(R.id.EncodeWithExtraAudio);

        // 窗口的tab
        paramTabs = findViewById(R.id.parameters_tab);


        // 外壳控件
        parametersWindow = findViewById(R.id.parameters_window);
        backArrow = findViewById(R.id.backArrow);
        btnConfirmEncode = findViewById(R.id.btn_confirm_encode);
        contentPlaceholder = findViewById(R.id.content_placeholder);
        tvParametersTitle = findViewById(R.id.tv_parameters_title);

        // 原生获取流信息
        fileHasVideo = hasVideo();
        fileHasAudio = hasAudio();

        // 实验功能开关(此版本不存在)
        // ......

        if (!hasVideo()) {
            encodeWithBrightnessBtn.setVisibility(View.GONE);
            encodeWithExtraAudioBtn.setVisibility(View.GONE);
        }

        if (!hasAudio()) {
            encodeWithExtractAudioBtn.setVisibility(View.GONE);
        }

        if (hasVideo()) {
            encodeWithMetadataBtn.setVisibility(View.GONE);
        }

        backButton.setOnClickListener(v -> {
            finish();
        });

        showMediaInfoBtn.setOnClickListener(v -> {
            Intent res = new Intent();
            res.putExtra("Function", "GetMediaInfo");
            setResult(RESULT_OK, res);
            finish();
        });

        playVideoBtn.setOnClickListener(v -> {
            Intent res = new Intent();
            res.putExtra("Function", "PlayVideo");
            setResult(RESULT_OK, res);
            finish();
        });

        encodeWithExtractAudioBtn.setOnClickListener(v -> {
                showParamWindow(R.layout.layout_extract_audio_params, getString(R.string.Selecting_parametersTitle));
                window = FunctionWindow.EXTRACT_AUDIO;
            }
        );

        // 【修改】调用通用方法加载编码器子布局，不再直接setVisible
        encodeWithOtherEncoderBtn.setOnClickListener(v -> {
                remuxMode = false;
                window = FunctionWindow.ENCODER;
                showParamWindow(R.layout.layout_encoder_params, getString(R.string.Selecting_parametersTitle));
            }
        );

        encodeWithCompressBtn.setOnClickListener(v -> {
                    showParamWindow(R.layout.layout_compress_params, getString(R.string.Selecting_parametersTitle));
                    window = FunctionWindow.COMPRESS;
            }
        );

        encodeWithTrimBtn.setOnClickListener(v -> {
                showParamWindow(R.layout.layout_trim_params, getString(R.string.Selecting_parametersTitle));
                window = FunctionWindow.TRIM;
            }
        );

        encodeWithBrightnessBtn.setOnClickListener(v -> {
                showParamWindow(R.layout.layout_brightness_params, getString(R.string.Selecting_parametersTitle));
                window = FunctionWindow.BRIGHTNESS;
                // brightness 输入框限制 -128~127
                EditText etBrightness = currentSubView.findViewById(R.id.et_brightness);
                etBrightness.setFilters(new android.text.InputFilter[]{ (source, start, end, dest, dstart, dend) -> {
                    String newVal = dest.subSequence(0, dstart) + source.toString() + dest.subSequence(dend, dest.length());
                    if (newVal.isEmpty() || newVal.equals("-")) return null; // 允许中间状态
                    try {
                        int val = Integer.parseInt(newVal);
                        return (val >= -128 && val <= 127) ? null : "";
                    } catch (NumberFormatException e) {
                        return "";
                    }
                }});
            }
        );

        encodeWithMetadataBtn.setOnClickListener(v -> {
                clearMetadataMode = false;
            window = FunctionWindow.METADATA;
                showParamWindow(R.layout.layout_metadata_params, getString(R.string.Selecting_parametersTitle));
            }
        );

        encodeWithExtraAudioBtn.setOnClickListener(v -> {
            showParamWindow(R.layout.layout_extra_audio_params, getString(R.string.Selecting_parametersTitle));
            window = FunctionWindow.EXTRA_AUDIO;
            }
        );

        // 返回箭头
        backArrow.setOnClickListener(v -> {
            if (parametersWindow.getVisibility() == View.VISIBLE) {
                hideParamWindow();
            } else {
                setResult(RESULT_CANCELED);
                finish();
            }
        });

        // 确认编码按钮
        btnConfirmEncode.setOnClickListener(v -> {
            if (window == FunctionWindow.EXTRACT_AUDIO) {
                if (currentSubView == null) return;

                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();

                if (outputPath.isEmpty()) {
                    Toast.makeText(this, getString(R.string.Selecting_toast_emptyOutputPath), Toast.LENGTH_SHORT).show();
                    return;
                }

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithExtractAudio");
                res.putExtra("OutputPath", outputPath);
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.ENCODER) {
                if (currentSubView == null) return;

                // 从 currentSubView 查找输入框
                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();

                if (outputPath.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_emptyOutputPath, Toast.LENGTH_SHORT).show();
                    return;
                }
                if (selectedVideoCodec.isEmpty() && selectedAudioCodec.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_noStream, Toast.LENGTH_SHORT).show();
                    return;
                }

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithOtherEncoders");
                res.putExtra("OutputPath", outputPath);
                res.putExtra("VideoCodec", selectedVideoCodec);
                res.putExtra("AudioCodec", selectedAudioCodec);
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.REMUX) {
                if (currentSubView == null) return;

                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();

                if (outputPath.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_emptyOutputPath, Toast.LENGTH_SHORT).show();
                    return;
                }
                if (selectedRemuxer.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_noStream, Toast.LENGTH_SHORT).show();
                    return;
                }

                // 用所选容器修正输出扩展名，C++ 端据此自动选择封装格式
                outputPath = withExtension(outputPath, extensionForRemuxer(selectedRemuxer));

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithRemux");
                res.putExtra("OutputPath", outputPath);
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.COMPRESS) {
                if (currentSubView == null) return;

                // 从 currentSubView 查找输入框
                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();

                if (outputPath.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_emptyOutputPath, Toast.LENGTH_SHORT).show();
                    return;
                }

                EditText et_compressLevel = currentSubView.findViewById(R.id.compressLevel);
                String compressLevel = et_compressLevel.getText().toString().trim();
                if ((compressLevel.length() != 1 && (compressLevel.length() == 2 && !compressLevel.equals("10"))) || compressLevel.isEmpty() ||
                        !('0' <= compressLevel.charAt(0) || compressLevel.charAt(0) <= '9') ) {
                    Toast.makeText(this, R.string.Selecting_toast_invalidCompressLevel, Toast.LENGTH_SHORT).show();
                    return;
                }
                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithCompress");
                res.putExtra("OutputPath", outputPath);
                res.putExtra("CompressLevel", compressLevel);
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.TRIM) {
                if (currentSubView == null) return;
                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();

                if (outputPath.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_emptyOutputPath, Toast.LENGTH_SHORT).show();
                    return;
                }

                int AV_TIME_BASE = 1000000; // C++ AV_TIME_BASE兼容

                EditText etStartTime = currentSubView.findViewById(R.id.startTimeSecond);
                double startTime = Double.parseDouble(etStartTime.getText().toString().trim());

                // duration 未知（=0）时跳过上限检查，避免合法时间被误判为非法
                double durationSec = (double)durationUs() / AV_TIME_BASE;
                if (startTime < 0 || (durationSec > 0 && startTime > durationSec)) {
                    Toast.makeText(this, R.string.Selecting_toast_invalidStartTime, Toast.LENGTH_SHORT).show();
                    return;
                }

                EditText etEndTime = currentSubView.findViewById(R.id.endTimeSecond);
                double endTime = Double.parseDouble(etEndTime.getText().toString().trim());
                if (endTime <= startTime) {
                    Toast.makeText(this, R.string.Selecting_toast_invalidEndTime, Toast.LENGTH_SHORT).show();
                    return;
                }

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithTrim");
                res.putExtra("OutputPath", outputPath);
                res.putExtra("StartTime", startTime);
                res.putExtra("EndTime", endTime);
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.BRIGHTNESS) {
                if (currentSubView == null) return;
                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();

                if (outputPath.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_emptyOutputPath, Toast.LENGTH_SHORT).show();
                    return;
                }

                if (!hasVideo()) {
                    Toast.makeText(this, R.string.Selecting_toast_noVideoStream, Toast.LENGTH_SHORT).show();
                    return;
                }

                EditText etBrightness = currentSubView.findViewById(R.id.et_brightness);
                int brightness = Integer.parseInt(etBrightness.getText().toString().trim());
                if (-128 > brightness || 127 < brightness) {
                    Toast.makeText(this, R.string.Selecting_toast_invalidBrightness, Toast.LENGTH_SHORT).show();
                    return;
                }

                EditText etGamma = currentSubView.findViewById(R.id.et_gamma);
                String gammaStr = etGamma.getText().toString().trim();
                float gamma = gammaStr.isEmpty() ? 1.0f : Float.parseFloat(gammaStr);

                if (gamma < 0.5f || 3.0f < gamma) {
                    Toast.makeText(this, R.string.Selecting_toast_invalidGamma, Toast.LENGTH_SHORT).show();
                    return;
                }

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithBrightness");
                res.putExtra("OutputPath", outputPath);
                res.putExtra("Brightness", brightness);
                res.putExtra("Gamma", gamma);
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.METADATA) {
                if (currentSubView == null) return;
                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();
                if (outputPath.isEmpty()) {
                    Toast.makeText(this, R.string.Selecting_toast_emptyOutputPath, Toast.LENGTH_SHORT).show();
                    return;
                }

                EditText etTitle = currentSubView.findViewById(R.id.et_title);
                EditText etAlbum = currentSubView.findViewById(R.id.et_album);
                EditText etArtist = currentSubView.findViewById(R.id.et_artist);
                EditText etDate = currentSubView.findViewById(R.id.et_date);
                EditText etLanguage = currentSubView.findViewById(R.id.et_language);
                EditText etAlbumArtist = currentSubView.findViewById(R.id.et_albumArtist);
                EditText etGenre = currentSubView.findViewById(R.id.et_genre);

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithMetadata");
                res.putExtra("OutputPath", outputPath);
                res.putExtra("Title", etTitle.getText().toString().trim());
                res.putExtra("Album", etAlbum.getText().toString().trim());
                res.putExtra("Artist", etArtist.getText().toString().trim());
                res.putExtra("Date", etDate.getText().toString().trim());
                res.putExtra("Language", etLanguage.getText().toString().trim());
                res.putExtra("AlbumArtist", etAlbumArtist.getText().toString().trim());
                res.putExtra("Genre", etGenre.getText().toString().trim());
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.CLEAR_METADATA) {
                if (currentSubView == null) return;
                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();
                if (outputPath.isEmpty()) {
                    Toast.makeText(this, getString(R.string.Selecting_toast_emptyOutputPath), Toast.LENGTH_SHORT).show();
                    return;
                }

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithClearMetadata");
                res.putExtra("OutputPath", outputPath);
                setResult(RESULT_OK, res);
                finish();
            }
            if (window == FunctionWindow.EXTRA_AUDIO) {
                if (currentSubView == null) return;
                EditText etOutputPath = currentSubView.findViewById(R.id.et_output_path);
                String outputPath = etOutputPath.getText().toString().trim();
                if (outputPath.isEmpty()) {
                    Toast.makeText(this, getString(R.string.Selecting_toast_emptyOutputPath), Toast.LENGTH_SHORT).show();
                    return;
                }

                EditText etAudioPath = currentSubView.findViewById(R.id.et_audioPath);
                String audioPath = etAudioPath.getText().toString().trim();
                if (audioPath.isEmpty()) {
                    Toast.makeText(this, getString(R.string.Selecting_toast_invalidAudioPath), Toast.LENGTH_SHORT).show();
                    return;
                }

                Intent res = new Intent();
                res.putExtra("Function", "EncodeWithExtraAudio");
                res.putExtra("OutputPath", outputPath);
                res.putExtra("AudioPath", audioPath);
                setResult(RESULT_OK, res);
                finish();
            }
        });
    }

    /**
     * 通用加载参数窗口
     */
    private void showParamWindow(int layoutId, String titleStr) {
        if (isParamAnimating) return;
        contentPlaceholder.removeAllViews();
        currentSubView = LayoutInflater.from(this).inflate(layoutId, contentPlaceholder, false);
        contentPlaceholder.addView(currentSubView);
        tvParametersTitle.setText(titleStr);

        // 如果打开的是编码器参数布局，在这里初始化spinner
        if (layoutId == R.layout.layout_encoder_params) {
            remuxInited = false;
            initEncoderSubView(currentSubView);
        }

        // 自动填充输出路径：/Download/<输入文件名>
        EditText etOutput = currentSubView.findViewById(R.id.et_output_path);
        if (etOutput != null && !inputFilePath.isEmpty()) {
            String fileName = inputFilePath.substring(inputFilePath.lastIndexOf('/') + 1);
            String downloadDir = android.os.Environment.getExternalStoragePublicDirectory(
                    android.os.Environment.DIRECTORY_DOWNLOADS).getAbsolutePath();
            etOutput.setText(downloadDir + "/" + fileName);
        }

        // 元数据布局：回车收起软键盘（不确认编码）
        if (layoutId == R.layout.layout_metadata_params) {
            attachEnterToHideKeyboard(currentSubView);
        }

        // 外部音频文件布局: 绑定filePicker和EditText
        if (layoutId == R.layout.layout_extra_audio_params) {
            FilePickerButton pickerBtn = currentSubView.findViewById(R.id.pick_audioPath);
            pickerBtn.setTargetEditText(currentSubView.findViewById(R.id.et_audioPath));
        }

        // 设置tab的分支
        setupTabs();


        // 入场动画：上滑 + 轻微缩放 + 淡入
        isParamAnimating = true;
        float dip = getResources().getDisplayMetrics().density;
        parametersWindow.clearAnimation();
        parametersWindow.setVisibility(View.VISIBLE);
        parametersWindow.setTranslationY(60f * dip);   // 从下方 60dp 开始
        parametersWindow.setScaleX(0.92f);
        parametersWindow.setScaleY(0.92f);
        parametersWindow.setAlpha(0f);
        parametersWindow.animate()
                .translationY(0f)
                .scaleX(1f)
                .scaleY(1f)
                .alpha(1f)
                .setDuration(280)
                .setInterpolator(new DecelerateInterpolator(1.5f))
                .withEndAction(() -> isParamAnimating = false)
                .start();
    }

    /**
     * 设置tab的内容
     */
    private void setupTabs() {
        paramTabs.clearOnTabSelectedListeners();
        paramTabs.removeAllTabs();

        if (window == FunctionWindow.ENCODER || window == FunctionWindow.REMUX) {
            // 切 tab 时切换"重新编码 / 容器重封装"两种模式的可见性
            Consumer<Boolean> applyRemux = remux -> {
                remuxMode = remux;
                window = remux ? FunctionWindow.REMUX : FunctionWindow.ENCODER;
                LinearLayout vGroup = currentSubView.findViewById(R.id.video_codec_group);
                LinearLayout aGroup = currentSubView.findViewById(R.id.audio_codec_group);
                LinearLayout remuxGroup = currentSubView.findViewById(R.id.remux_group);

                if (vGroup != null)
                    vGroup.setVisibility(remux ? View.GONE : (fileHasVideo ? View.VISIBLE : View.GONE));
                if (aGroup != null)
                    aGroup.setVisibility(remux ? View.GONE : (fileHasAudio ? View.VISIBLE : View.GONE));
                if (remuxGroup != null)
                    remuxGroup.setVisibility(remux ? View.VISIBLE : View.GONE);

                // 第一次进入重封装页时才初始化格式下拉框，避免来回切换重置用户选择
                if (remux && !remuxInited) {
                    remuxInited = true;
                    initEncoderSubView(currentSubView);
                }
            };

            // 默认第一个 tab 是"重新编码"
            paramTabs.addTab(paramTabs.newTab().setText(R.string.Selecting_re_encode));
            paramTabs.addTab(paramTabs.newTab().setText(R.string.Selecting_remux));
            paramTabs.setVisibility(View.VISIBLE);

            // 先选中再注册监听，避免程序性选中回调
            paramTabs.getTabAt(0).select();
            applyRemux.accept(false);

            // 只关心"选中"事件，用 lambda 一行注册
            onTabSelected(pos -> applyRemux.accept(pos == 1));
        } else if (window == FunctionWindow.METADATA || window == FunctionWindow.CLEAR_METADATA) {
            // 第一个 tab 是"设置元数据"
            Consumer<Boolean> applyMetadataClear = clear -> {
                clearMetadataMode = clear;
                window = clear ? FunctionWindow.CLEAR_METADATA : FunctionWindow.METADATA;
                LinearLayout metadataGroup = currentSubView.findViewById(R.id.ll_metadata_group);
                if (metadataGroup != null)
                    metadataGroup.setVisibility(clear ? View.GONE : View.VISIBLE);
            };
            paramTabs.addTab(paramTabs.newTab().setText(getString(R.string.Selecting_set)));
            paramTabs.addTab(paramTabs.newTab().setText(getString(R.string.Selecting_clear)));
            paramTabs.setVisibility(View.VISIBLE);

            // 选中第一个 tab
            paramTabs.getTabAt(0).select();
            applyMetadataClear.accept(false);

            onTabSelected(pos -> applyMetadataClear.accept(pos == 1));
        } else {
            // 其它功能窗口不显示顶部选项
            remuxMode = false;
            clearMetadataMode = false;
            paramTabs.setVisibility(View.GONE);
        }
    }

    /**
     * TabLayout.OnTabSelectedListener 有 3 个抽象方法，不是函数式接口，无法直接写成 lambda;
     * 这里只暴露"某个 tab 被选中"这一个回调，调用处可简化为 pos -> { ... }
     */
    private void onTabSelected(IntConsumer handler) {
        paramTabs.addOnTabSelectedListener(new TabLayout.OnTabSelectedListener() {
            @Override
            public void onTabSelected(TabLayout.Tab tab) {
                handler.accept(tab.getPosition());
            }

            @Override
            public void onTabUnselected(TabLayout.Tab tab) {
            }

            @Override
            public void onTabReselected(TabLayout.Tab tab) {
            }
        });
    }

    /**
     * muxer 名转输出扩展名
     */
    private static String extensionForRemuxer(String muxer) {
        switch (muxer) {
            case "matroska":
                return "mkv";
            case "adts":
                return "aac";
            default:
                return muxer;
        }
    }

    /**
     * 替换路径的扩展名
     */
    private static String withExtension(String path, String ext) {
        int slash = path.lastIndexOf('/');
        int dot = path.lastIndexOf('.');
        if (dot > slash) path = path.substring(0, dot);
        return path + "." + ext;
    }

    /**
     * 递归遍历 View 树，给所有 EditText 挂回车：收起软键盘（不确认编码）
     */
    private void attachEnterToHideKeyboard(View view) {
        if (view instanceof EditText) {
            EditText et = (EditText) view;
            et.setOnEditorActionListener((v, actionId, event) -> {
                if (actionId == EditorInfo.IME_ACTION_DONE ||
                    actionId == EditorInfo.IME_ACTION_NEXT ||
                    actionId == EditorInfo.IME_ACTION_GO ||
                    actionId == EditorInfo.IME_ACTION_SEND ||
                    actionId == EditorInfo.IME_ACTION_UNSPECIFIED) {
                    hideKeyboard(et);
                    return true;
                }
                return false;
            });
            et.setOnKeyListener((v, keyCode, event) -> {
                if (keyCode == android.view.KeyEvent.KEYCODE_ENTER
                        && event.getAction() == android.view.KeyEvent.ACTION_UP) {
                    hideKeyboard(et);
                    return true;
                }
                return false;
            });
        } else if (view instanceof ViewGroup) {
            ViewGroup group = (ViewGroup) view;
            for (int i = 0; i < group.getChildCount(); i++) {
                attachEnterToHideKeyboard(group.getChildAt(i));
            }
        }
    }

    /** 收起软键盘并清除焦点 */
    private void hideKeyboard(View view) {
        android.view.inputmethod.InputMethodManager imm =
            (android.view.inputmethod.InputMethodManager) getSystemService(Activity.INPUT_METHOD_SERVICE);
        if (imm != null) {
            imm.hideSoftInputFromWindow(view.getWindowToken(), 0);
        }
        view.clearFocus();
    }

    /**
     * 退场动画（下滑 + 轻微缩放 + 淡出），供返回箭头 / 返回键共用
     */
    private void hideParamWindow() {
        if (isParamAnimating || parametersWindow.getVisibility() != View.VISIBLE) return;
        isParamAnimating = true;
        float dip = getResources().getDisplayMetrics().density;
        parametersWindow.clearAnimation();
        parametersWindow.animate()
                .translationY(50f * dip)
                .scaleX(0.96f)
                .scaleY(0.96f)
                .alpha(0f)
                .setDuration(200)
                .setInterpolator(new AccelerateInterpolator(1.5f))
                .withEndAction(() -> {
                    parametersWindow.setVisibility(View.GONE);
                    // 复位变换，避免下次入场时继承残留状态
                    parametersWindow.setTranslationY(0f);
                    parametersWindow.setScaleX(1f);
                    parametersWindow.setScaleY(1f);
                    parametersWindow.setAlpha(1f);
                    window = FunctionWindow.NONE;
                    remuxMode = false;
                    remuxInited = false;
                    isParamAnimating = false;
                })
                .start();
    }

    private String getFilePathWithoutExt(String path) {
        if (path == null || path.isEmpty()) return path;

        // 先找到最后一个路径分隔符，只看文件名部分
        int sep = Math.max(path.lastIndexOf('/'), path.lastIndexOf('\\'));
        String fileName = path.substring(sep + 1);

        int dot = fileName.lastIndexOf('.');
        // dot == 0 说明是 .xxx 隐藏文件，不处理
        if (dot <= 0) {
            return path;
        }
        // 拼接目录 + 去掉扩展名的文件名
        String dir = path.substring(0, sep + 1);
        return dir + fileName.substring(0, dot);
    }

    /**
     * 初始化编码器子布局内的控件（spinner、显示隐藏分组）
     */
    private void initEncoderSubView(View subView) {
        LinearLayout videoCodecGroup = subView.findViewById(R.id.video_codec_group);
        Spinner spinnerVideoCodec    = subView.findViewById(R.id.spinner_video_codec);
        LinearLayout audioCodecGroup = subView.findViewById(R.id.audio_codec_group);
        Spinner spinnerAudioCodec    = subView.findViewById(R.id.spinner_audio_codec);
        LinearLayout remuxGroup      = subView.findViewById(R.id.remux_group);
        Spinner spinnerFormat        = subView.findViewById(R.id.spinner_format);
        EditText etOutputPath        = subView.findViewById(R.id.et_output_path);

        // 使用编码器重新编码
        if (!remuxMode) {
            // 视频编码器
            if (fileHasVideo) {
                videoCodecGroup.setVisibility(View.VISIBLE);
                final String[] videoNames = {"libx264", "libx265", "mpeg4", "mpeg2video"};
                String[] videoLabels = {
                        "H.264 (AVC)",
                        "H.265 (HEVC)",
                        "MPEG-4",
                        "MPEG-2"
                };
                ArrayAdapter<String> vAdapter = new ArrayAdapter<>(
                        this, R.layout.spinner_item, videoLabels);
                vAdapter.setDropDownViewResource(R.layout.spinner_drop_item);
                spinnerVideoCodec.setAdapter(vAdapter);
                spinnerVideoCodec.setSelection(0);
                selectedVideoCodec = videoNames[0];

                spinnerVideoCodec.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                        selectedVideoCodec = videoNames[position];
                    }

                    @Override
                    public void onNothingSelected(AdapterView<?> parent) {
                        selectedVideoCodec = videoNames[0];
                    }
                });
            } else {
                videoCodecGroup.setVisibility(View.GONE);
                selectedVideoCodec = "";
            }

            // 音频编码器
            if (fileHasAudio) {
                audioCodecGroup.setVisibility(View.VISIBLE);
                final String[] audioNames = {"aac", "libmp3lame", "pcm_s16le", "flac", "opus",
                        "pcm_s24le", "vorbis"};
                String[] audioLabels = {
                        "AAC (aac)",
                        "MP3 (libmp3lame)",
                        "PCM 16bit (pcm_s16le)",
                        "FLAC (flac)",
                        "OPUS",
                        "PCM 24bit (pcm_s24le)",
                        "VORBIS"
                };
                ArrayAdapter<String> aAdapter = new ArrayAdapter<>(
                        this, R.layout.spinner_item, audioLabels);
                aAdapter.setDropDownViewResource(R.layout.spinner_drop_item);
                spinnerAudioCodec.setAdapter(aAdapter);
                spinnerAudioCodec.setSelection(0);
                selectedAudioCodec = audioNames[0];

                spinnerAudioCodec.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                        selectedAudioCodec = audioNames[position];
                    }

                    @Override
                    public void onNothingSelected(AdapterView<?> parent) {
                        selectedAudioCodec = audioNames[0];
                    }
                });
            } else {
                audioCodecGroup.setVisibility(View.GONE);
                selectedAudioCodec = "";
            }
        } else { // 重封装
            if (fileHasVideo) {
                final String[] remuxerNames = {
                        "matroska", "mp4", "mov",
                        "avi"
                };
                final String[] formatLabels = {
                        "MKV", "MP4", "MOV",
                        "AVI"
                };
                final String[] formatNames = {
                        ".mkv", ".mp4", ".mov",
                        ".avi"
                };

                ArrayAdapter<String> aAdapter = new ArrayAdapter<>(
                        this, R.layout.spinner_item, formatLabels);
                aAdapter.setDropDownViewResource(R.layout.spinner_drop_item);
                spinnerFormat.setAdapter(aAdapter);
                spinnerFormat.setSelection(0);
                selectedRemuxer = remuxerNames[0];

                spinnerFormat.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                        selectedRemuxer = remuxerNames[position];
                        etOutputPath.setText(
                                getFilePathWithoutExt(etOutputPath.getText().toString().trim()) + formatNames[position]
                        );
                        if ("avi".equals(selectedRemuxer)) {
                            Toast.makeText(Selecting.this, R.string.Selecting_toast_aviUnsupported,
                                    Toast.LENGTH_LONG).show();
                        }
                    }

                    @Override
                    public void onNothingSelected(AdapterView<?> parent) {
                        selectedRemuxer = remuxerNames[0];
                        etOutputPath.setText(
                                getFilePathWithoutExt(etOutputPath.getText().toString().trim()) + formatNames[0]
                        );
                    }
                });
            }

           else {
                final String[] remuxerNames = {
                        "matroska", "mp3", "adts",
                        "wav", "ogg"
                };
                final String[] formatLabels = {
                        "MKA", "MP3", "AAC",
                        "WAV", "OGG/OGA"
                };
                final String[] formatNames = {
                        ".mka", ".mp3", ".aac",
                        ".wav", ".ogg"
                };

                ArrayAdapter<String> aAdapter = new ArrayAdapter<>(
                        this, R.layout.spinner_item, formatLabels);
                aAdapter.setDropDownViewResource(R.layout.spinner_drop_item);
                spinnerFormat.setAdapter(aAdapter);
                spinnerFormat.setSelection(0);
                selectedRemuxer = remuxerNames[0];

                spinnerFormat.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                        selectedRemuxer = remuxerNames[position];
                        etOutputPath.setText(
                                getFilePathWithoutExt(etOutputPath.getText().toString().trim()) + formatNames[position]
                        );
                        if ("avi".equals(selectedRemuxer)) {
                            Toast.makeText(Selecting.this, R.string.Selecting_toast_aviUnsupported,
                                    Toast.LENGTH_LONG).show();
                        }
                    }

                    @Override
                    public void onNothingSelected(AdapterView<?> parent) {
                        selectedRemuxer = remuxerNames[0];
                        etOutputPath.setText(
                                getFilePathWithoutExt(etOutputPath.getText().toString().trim()) + formatNames[0]
                        );
                    }
                });
            }
        }
    }

    @Override
    public void onBackPressed() {
        if (parametersWindow.getVisibility() == View.VISIBLE) {
            hideParamWindow();
        } else {
            super.onBackPressed();
        }
    }

    public native String getInputFileName();
    public native boolean hasVideo();
    public native boolean hasAudio();
    public native long durationUs();
    public native boolean checkEnableExperimentalFunction();
    public native String getSuggestedExtension(boolean wantVideo, boolean wantAudio);
}
