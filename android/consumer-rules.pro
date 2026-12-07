# Keep JNI native entry points and loader hooks under R8 minification
-keep class com.traverse.offlinerouting.NativeLoader { *; }
-keepclasseswithmembernames,includedescriptorclasses class com.traverse.offlinerouting.** {
    native <methods>;
}
