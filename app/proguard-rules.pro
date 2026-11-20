# ============================================================
# proguard-rules.pro
# R8 混淆 / 资源裁剪的保留规则
#
# 关键约束：native 层通过
#   FindClass("com/kgmdecoder/app/MainActivity")
#   GetStaticMethodID(..., "showText" / "callJavaSetProgress" / ...)
# 字符串反射调用 Java 方法与类，R8 一旦重命名/移除就会 UnsatisfiedLinkError
# 或 NoSuchMethodError，因此本包内的类名与方法名必须完整保留。
# ============================================================

# ---------- JNI：native 方法名不能被混淆 ----------
-keepclasseswithmembernames class * {
    native <methods>;
}

# ---------- 本应用包：类名/成员全部保留（JNI 反射 + XML 布局按类名实例化）----------
-keep class com.kgmdecoder.app.** { *; }

# 播放器回调接口由 native 调用
-keep interface com.kgmdecoder.app.YsPlayerInterface { *; }

# ---------- 自定义 View：XML 布局按全类名构造 ----------
-keep public class * extends android.view.View {
    public <init>(android.content.Context);
    public <init>(android.content.Context, android.util.AttributeSet);
    public <init>(android.content.Context, android.util.AttributeSet, int);
}

# ---------- 保留行号，便于崩溃定位 ----------
-keepattributes SourceFile,LineNumberTable
-renamesourcefileattribute SourceFile

# ---------- 第三方库缺失引用告警（仅告警，不阻断构建）----------
-dontwarn org.jetbrains.annotations.**
