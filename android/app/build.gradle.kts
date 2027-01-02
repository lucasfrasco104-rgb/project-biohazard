// Explicit imports: Gradle's `java` extension accessor shadows the `java`
// package in Kotlin DSL, so qualified `java.security...`/`java.util...`
// names do not resolve here (CI run 50348290354). Use the simple names.
import java.io.File
import java.security.MessageDigest
import java.util.Base64

plugins { id("com.android.application") }

android {
    namespace = "ch.plum.re7recomp"
    compileSdk = 35
    ndkVersion = System.getenv("ANDROID_NDK")?.let { file(it).name } ?: "27.2.12479018"
    buildToolsVersion = "35.0.0"
    defaultConfig {
        applicationId = "ch.plum.re7recomp"
        // Separate AOT/full-precompile variant (exp/aot-compilar-tudo):
        // installs BESIDE the main app as ch.plum.re7recomp.aot with its
        // own data (game import, saves, caches, prefs all separate), so
        // comparing it never overwrites the proven Lazy JIT install.
        applicationIdSuffix = ".aot"
        minSdk = 29
        targetSdk = 35
        // Own version line for the separate package: 10000 + base code
        // (91 = main 1.0.19 fixed-key/shader-warmup base) so it can
        // never be confused with a main-line code (88/89/90/91 taken
        // there) nor with previous AOT builds (10090/10091, never
        // reused). 10092 = hot-first warmup metadata/preservation
        // order (compile order itself stays internal to DXVK).
        // 10093 = real DXVK 3.2.1 hot-first compile buckets
        // (prepare_321.py step 16, HP_DXVK_HOTFIRST, AOT only).
        // 10094 = reviewer fix: unrecorded shaders stay Normal
        // (never demoted to Low; signal is compile-miss only).
        // 10095 = master hot-first catalog (bundled placeholder
        // asset + user update file, local recording keeps
        // absolute priority, gameplay-tagged master entries fill
        // unused High slots) + elapsed-seconds recording metadata
        // for catalog curation (no priority change from elapsed;
        // no reliable menu signal, see CATALOGO_MESTRE_REPORT.md).
        // 10096 = CI cache test build (third_party/Gradle/Cargo/
        // ccache/libre2jit caches; no APK content change intended).
        // Next AOT build increments from 10096.
        // 10102 = TSO mode 4 experiment (SE64_JIT_TSO=4: LDAPR/STLR via
        // FEAT_LRCPC, hwcap-gated with automatic fallback to mode 3;
        // default unchanged, kill-switch SE64_JIT_TSO=3). Local only
        // until the owner orders the upload.
        // 10103 = TSO mode 4 launcher toggle (Settings > Performance,
        // "Fast TSO (LDAPR, experimental)", pref tso_fast, default
        // OFF; on exports SE64_JIT_TSO=4, off exports explicit 3).
        // Local only until the owner orders the upload.
        // 10104 = safe boundary fast-paths in one build (small
        // memcpy/memmove/memset inline, exact hardware sqrtf/sqrt,
        // TID/TLS via cached TEB pointer, recursive CS mirror
        // store dropped, TryAcquireSRWLock fast, symbol-resolution
        // cache incl. unknown, COM redundant-setter dedup with
        // HP_COM_DEDUP=0; approximate math rejected with proof).
        // Local only until the owner orders the upload.
        // 10105 = dispatcher L1 in SeCpu + array COM dedup +
        // adaptive CS/SRW spin + CS stats + superlog batching +
        // HP_WORKER_MASK A/B. Phone log regressed (heavy p50
        // 77.9 -> 100.0 ms, arena::l1_for 13-30% of samples).
        // 10106 = 10104 behaviour by default: every 10105 item
        // above is opt-in only (=1), none proved lower ms in
        // the 10105 log; HP_WORKER_MASK was already opt-in.
        // Local only until the owner orders the upload.
        // 10107 = audit 2026-12-27 bug fixes B1-B9 + H1/H2/H5/H6
        // + M3/M5 + opt-in M1 trylock record (default off); no
        // default behaviour/perf change beyond the fixes. See
        // CORRECOES_10107_REPORT.md. Local only until the owner
        // orders the upload.
        // 10108/10109 = single test build (FristOneRR v3.7.0 test
        // option + light game profile default ON + light-shader
        // swap infra + build-time fixes). Owner phone test of
        // 10109 was worse; light profile + shader-swap infra
        // REMOVED in 10110 (see LIMPEZA_REPORT.md), v3.7.0 test
        // option and build-time fixes kept.
        // 10110 = cleanup back to 10106/10104 behaviour + lock-
        // dispute measurement extension (HP_CS_STATS opt-in via
        // perf_log toggle, default OFF; entries/wait-time per
        // lock). No default perf change. Local only until the
        // owner orders the upload. See PLANO_SEMANAS.md.
        // 10111 = weeks-plan item 2: worker busy-wait nap
        // (HP_WORKER_YIELD opt-in, Performance toggle, default
        // OFF; every 32nd tight sched_yield naps 100 us, isolated
        // yields never sleep). No default perf change. Local only
        // until the owner orders the upload. See PLANO_SEMANAS.md.
        // 10112 = mapa do peso: wait-by-type measurement
        // (obj/condvar/WaitOnAddress/sleep, 1-in-64 sampled;
        // lock/yield reuse cs-stats/wave12 counters), boundary/
        // COM/guest estimated thread-time per frame, memory
        // growth by category, copyable MAPA_DO_PESO block per
        // window. All behind the perf_log telemetry toggle,
        // default OFF. No default perf change. Local only until
        // the owner orders the upload. See MAPA_DO_PESO.md.
        // 10113 = runtime/JIT rodadas 1-20 (all opt-in/OFF by
        // default, default identical to 10112) + Launcher visual
        // J/K/L fita identical to the owner's three prints
        // (Launcher.java + 52 jkl_* strings in the 5 locales; no
        // pref, listener or stored value changed). See
        // OTIMIZACOES_JIT_RUNTIME_REPORT.md. Owner order: "pode
        // subir a build se acabou com tudo feito ate agora".
        // Run 120 was cancelled before building, so 10113 is not
        // reused: 10114 = 10113 + fine visual fixes from the print
        // review (filled pill ring #C9A959, both headers sp 21)
        // and "Mais opcoes" moved to Sistema so Graficos shows
        // only the four rows of the print.
        // 10115 = 10114 + affinity fix for the big-only top-app
        // cpuset (log 10114: 33 guest-workers pinned to cpu6,
        // mask=0x40 was 0xc0; now workers keep both A76 and
        // main/present -12 > workers capped -8), the folder-picker
        // fix (EXTRA_INITIAL_URI + SHOW_ADVANCED) and the 7 new
        // opt-in toggles in Mais opcoes (all default OFF, exported
        // by Re7Activity; captions/rotulos say the 3 codegen ones
        // recompile the JIT cache on first use). Plus [sys]
        // curmask/maxmhz/cpuset_top logging. Owner order: "pode
        // subir quando concluir".
        // 10116 = 10115 + secao 24 (gate warm_cache_pdata encerra
        // o jit-pre-spawn), 25, 26, 27 (hot_cfg no ThreadL1, ramos
        // frios do nt_direct, se_dispatch_bridge visivel no dladdr)
        // e 28 (CS/SRW inline com caminho contendido fora de linha),
        // AutoBackup/backup em thread, insets imersivos, Kraid OFF
        // default, export com appendHead 16 KB, 7 botoes + TSO
        // rapido default ON. Owner order: "pode subir com tudo!!".
        // 10117 = 10116 + secao 29 (29a nome por modulo+offset no
        // hosttop/waittop, 29b-1 yieldtop com LR de quem chamou
        // sched_yield, 29d [sys] cpus_allowed + fallback max_freq,
        // 29e sampler volta a medir a thread main, 29f cs-stats
        // amostrado 1 em 8 enters, rva= no guest_top) e secao 31
        // (botao opt-in "Lote no superlog", default OFF, HP_SL_BATCH
        // =1/0; prova do batch no test_superlog). Owner order:
        // "pois podem subir".
        // 10120 (ordem do gloki 02/01 "pode subir"): d_cv2 (single/
        // broadcast, chamador e cv), escape do little-only (worker
        // >= 20% de um nucleo ganha 0xfc, histerese so alarga) e sonda
        // hleslow (top-8 imports do ramo lento por janela, so log).
        // Tudo opt-in/so log; nenhum default mudou. Secoes 39b, 41 e 42.
        versionCode = 10120
        versionName = "1.0.41-aot.8"
        ndk { abiFilters += "arm64-v8a" }
        val isLazy = System.getenv("RE2_LAZY_JIT") != "0"
        buildConfigField("boolean", "LAZY_JIT", isLazy.toString())
        // Gates the first-run seeding of compile-all + wait defaults in
        // Launcher. The field must exist: Launcher references
        // BuildConfig.AOT_VARIANT, so a build without it fails to
        // compile (fail-safe) instead of silently keeping main-line
        // defaults. Porting this to the main line means setting it
        // false there, explicitly.
        buildConfigField("boolean", "AOT_VARIANT", "true")
    }
    buildFeatures { buildConfig = true }
    packaging {
        jniLibs {
            useLegacyPackaging = true
            /* Preserve patchelf-patched .dynstr PT_LOAD alignment on prebuilt Turnip;
             * AGP's llvm-strip shifts .dynstr offset and breaks dlopen on Android 15/16. */
            keepDebugSymbols += "**/libvulkan_turnip.so"
            keepDebugSymbols += "**/libvulkan_turnip27.so"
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

// Launcher icons are pushed as base64 TEXT (tools/launcher-icons/*.png.b64)
// because the owner's push tooling only carries UTF-8 files; the PNGs under
// src/main/res are generated output of this task, not the source of truth.
// It runs before every *Resources task (and preBuild), decodes each .b64,
// verifies PNG signature + IHDR dimensions + SHA-256, and overwrites the
// res PNG only when the bytes differ (idempotent, no mtime churn locally).
// A missing/corrupt/mismatched .b64 fails the build instead of silently
// shipping whatever stale icon happened to be in the checkout. When the
// approved artwork changes, regenerate the .b64 files AND the hashes below
// (see tools/launcher-icons/README.md); never edit the res PNGs directly.
val launcherIconSpecs = mapOf(
    // b64 file -> (res-relative PNG, width to height, sha256 of PNG bytes)
    "mipmap-mdpi_ic_launcher.png.b64" to Triple(
        "mipmap-mdpi/ic_launcher.png", 48 to 48,
        "ee8b8b2f4596acf33f6250e39d39dbf56347dcfa878e6a1b68eda71ccd711f11"),
    "mipmap-hdpi_ic_launcher.png.b64" to Triple(
        "mipmap-hdpi/ic_launcher.png", 72 to 72,
        "7db8b745d939263420b7f18c89bdc209089f68a4ea8c9a9e15b930e854192c84"),
    "mipmap-xhdpi_ic_launcher.png.b64" to Triple(
        "mipmap-xhdpi/ic_launcher.png", 96 to 96,
        "8b977f9484b60f394763fed8101598b57408817a9bdc59f136493b5324cc51fd"),
    "mipmap-xxhdpi_ic_launcher.png.b64" to Triple(
        "mipmap-xxhdpi/ic_launcher.png", 144 to 144,
        "fe402fd6200508ccba05a7c71d76d848f60bbeeb341bfa2b87b5c37b408631e1"),
    "mipmap-xxxhdpi_ic_launcher.png.b64" to Triple(
        "mipmap-xxxhdpi/ic_launcher.png", 192 to 192,
        "2a16f72b160e5051d9924feeb9a632a8442803f887f24e5049c5e98feb45adac"),
    "drawable-xxxhdpi_ic_launcher_foreground.png.b64" to Triple(
        "drawable-xxxhdpi/ic_launcher_foreground.png", 432 to 432,
        "a145c8dcfb7c10fe78441505e2e803d4ea89521594569bae839f2f4b38b28864"),
    // Themed-icon silhouette (API 33+ monochrome layer); same .b64 route
    // so the binary never has to be pushed.
    "drawable-xxxhdpi_ic_launcher_monochrome.png.b64" to Triple(
        "drawable-xxxhdpi/ic_launcher_monochrome.png", 432 to 432,
        "d1de907af04588b0265a3f0849e4b59d7f5b4053b13fee0890bebfc7ccea5ce2"),
)
val launcherIconsB64Dir = rootProject.file("../tools/launcher-icons")
val launcherIconsResDir = file("src/main/res")
val materializeLauncherIcons by tasks.registering {
    description = "Decodes tools/launcher-icons/*.png.b64 over the res launcher PNGs."
    group = "build"
    inputs.dir(launcherIconsB64Dir)
    outputs.files(launcherIconSpecs.values.map { File(launcherIconsResDir, it.first) })
    // Always verify: the res PNGs may be stale (old checkout) even when the
    // .b64 inputs are unchanged, and the check itself is six small files.
    outputs.upToDateWhen { false }
    doLast {
        val pngSignature = byteArrayOf(
            0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A)
        for ((b64Name, spec) in launcherIconSpecs) {
            val (destRel, dims, expectedSha256) = spec
            val b64File = File(launcherIconsB64Dir, b64Name)
            if (!b64File.isFile) {
                throw GradleException(
                    "Launcher icon source missing: $b64File " +
                        "(regenerate it per tools/launcher-icons/README.md)")
            }
            val bytes = try {
                Base64.getDecoder()
                    .decode(b64File.readText().filter { !it.isWhitespace() })
            } catch (e: IllegalArgumentException) {
                throw GradleException("Launcher icon $b64Name is not valid base64: ${e.message}")
            }
            fun fail(reason: String): Nothing = throw GradleException(
                "Launcher icon $b64Name $reason; refusing to build with a " +
                    "corrupt or wrong icon (see tools/launcher-icons/README.md)")
            if (bytes.size < 33 ||
                !bytes.copyOfRange(0, 8).contentEquals(pngSignature) ||
                String(bytes, 12, 4, Charsets.US_ASCII) != "IHDR"
            ) fail("did not decode to a PNG")
            fun be32(offset: Int): Int =
                ((bytes[offset].toInt() and 0xFF) shl 24) or
                    ((bytes[offset + 1].toInt() and 0xFF) shl 16) or
                    ((bytes[offset + 2].toInt() and 0xFF) shl 8) or
                    (bytes[offset + 3].toInt() and 0xFF)
            if (be32(16) != dims.first || be32(20) != dims.second) {
                fail("decoded to ${be32(16)}x${be32(20)}, expected ${dims.first}x${dims.second}")
            }
            val sha256 = MessageDigest.getInstance("SHA-256")
                .digest(bytes)
                .joinToString("") { "%02x".format(it.toInt() and 0xFF) }
            if (sha256 != expectedSha256) {
                fail("sha256 $sha256 does not match the pinned $expectedSha256")
            }
            val dest = File(launcherIconsResDir, destRel)
            if (!dest.isFile || !dest.readBytes().contentEquals(bytes)) {
                dest.parentFile.mkdirs()
                dest.writeBytes(bytes)
                logger.lifecycle("materializeLauncherIcons: wrote $destRel from $b64Name")
            }
        }
    }
}
tasks.configureEach {
    // Every *Resources task (merge/process/package/compile/generate, all
    // variants) plus preBuild: with org.gradle.parallel=true an explicit
    // dependency is the only ordering guarantee before AAPT reads res/.
    if (name.endsWith("Resources") || name == "preBuild") {
        dependsOn(materializeLauncherIcons)
    }
}
