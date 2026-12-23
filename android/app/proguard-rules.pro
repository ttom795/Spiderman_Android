# Port: R8 obfuscation for release builds (0.27.7). minifyEnabled renames,
# removes unused code, inlines and reduces structure wherever it's safe to -
# these rules say where it isn't safe, because something finds the class or
# method by its literal name instead of a normal Java reference.

# Every native method: JNI resolves "nInit" etc. by the mangled class+method
# name at link time (there's no JNI_OnLoad/RegisterNatives on our side), so
# renaming either side breaks the link with no compile-time warning.
-keepclasseswithmembernames class * {
    native <methods>;
}

# SDL's own native code (SDL_android.c) hardcodes "org/libsdl/app/SDLActivity"
# and friends with FindClass + RegisterNatives using literal method name/
# signature strings. Keep the whole package, names and members, untouched.
-keep class org.libsdl.app.** { *; }
-keepclassmembers class org.libsdl.app.** { *; }

# Activities named in the manifest (android:name uses the real class name).
-keep class com.tj.spidermandroid.** { *; }

-dontwarn org.libsdl.app.**
