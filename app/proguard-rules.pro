# Keep JNI entry points for native audio engine
-keepclasseswithmembernames class * {
    native <methods>;
}
-keep class com.hires.player.audio.NativeAudioEngine { *; }
