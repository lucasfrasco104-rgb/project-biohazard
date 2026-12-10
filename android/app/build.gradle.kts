plugins { id("com.android.application") }

android {
    namespace = "ch.plum.re7recomp"
    compileSdk = 35
    ndkVersion = System.getenv("ANDROID_NDK")?.let { file(it).name } ?: "27.3.13750724"
    buildToolsVersion = "35.0.0"
    defaultConfig {
        applicationId = "ch.plum.re7recomp"
        minSdk = 29
        // targetSdk 35 (item 3, buildcfg 2026-12-10): do not raise without
        // re-checking (a) 16 KiB ELF page alignment of the prebuilt Turnip .so
        // (patchelf-patched; Android 15+ refuses non-16 KiB-aligned libs for
        // targetSdk 35+ apps on 16 KiB-page devices) and (b) the new targetSdk's
        // behavior changes. File access does NOT depend on targetSdk: game data
        // is reached via SAF + app-specific storage, which needs no permission
        // at any API level (see AndroidManifest.xml).
        targetSdk = 35
        versionCode = 23
        versionName = "0.3.12-mali1-diag"
        ndk { abiFilters += "arm64-v8a" }
        val isLazy = System.getenv("RE2_LAZY_JIT") != "0"
        buildConfigField("boolean", "LAZY_JIT", isLazy.toString())
    }
    buildFeatures { buildConfig = true }
    packaging {
        jniLibs {
            useLegacyPackaging = true
            /* Preserve patchelf-patched .dynstr PT_LOAD alignment on prebuilt Turnip;
             * AGP's llvm-strip shifts .dynstr offset and breaks dlopen on Android 15/16. */
            keepDebugSymbols += "**/libvulkan_turnip.so"
        }
    }
    androidResources {
        noCompress += "bin"
    }
    val ks = System.getenv("RE2_KEYSTORE")
    signingConfigs {
        if (ks != null) create("own") {
            storeFile = file(ks)
            storePassword = System.getenv("RE2_KEYSTORE_PASSWORD")
            keyAlias = System.getenv("RE2_KEY_ALIAS")
            keyPassword = System.getenv("RE2_KEY_PASSWORD")
        }
    }
    buildTypes {
        getByName("debug") { isDebuggable = true }
        getByName("release") {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName(if (ks != null) "own" else "debug")
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }
}
