plugins { id("com.android.application") }

android {
    namespace = "ch.plum.re7recomp"
    compileSdk = 35
    ndkVersion = System.getenv("ANDROID_NDK")?.let { file(it).name } ?: "27.2.12479018"
    buildToolsVersion = "35.0.0"
    defaultConfig {
        applicationId = "ch.plum.re7recomp"
        minSdk = 29
        targetSdk = 35
        versionCode = 54
        versionName = "0.5.13-exp"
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
        // Integrated ready-made cache ZIP: already compressed, store as-is
        // (no double compression, AssetManager.openFd can report its size).
        noCompress += "zip"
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
