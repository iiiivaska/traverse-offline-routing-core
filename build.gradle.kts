plugins {
    kotlin("jvm") version "2.1.20"
}

group = "com.traverse.sdk"
version = "0.2.1-SNAPSHOT"

val unifiedNative: Boolean = providers.gradleProperty("traverse.unifiedNative")
    .map { it.equals("true", ignoreCase = true) }
    .orElse(false)
    .get()

val resolvedNativeLibraryName: String =
    if (unifiedNative) "traverse_native_core" else "traverse_offline_routing_core"

sourceSets {
    main {
        kotlin.srcDir("android/src/main/kotlin")
    }
}

tasks.register("printNativeLoaderConfig") {
    doLast {
        println("offline-routing-core unifiedNative=$unifiedNative lib=$resolvedNativeLibraryName")
    }
}
