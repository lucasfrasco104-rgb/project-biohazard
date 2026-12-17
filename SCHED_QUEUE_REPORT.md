# Fila escalonamento + swapchain + HLE (2026-12-17, programador)

Base: `exp/integra-fila-0516`, árvore = `763d964` (0.5.24-exp/code 65;
HEAD local pré-fila `3948842`, diff de árvore vazio vs `763d964`).
Sem promessa de FPS: tudo abaixo é hipótese gated, teste no celular decide.
Default de cada experimento = comportamento 0.5.24 (exceto HLE extra,
semântica idêntica, kill-switch `HP_HLE_EXTRA=0`, e telemetria nova).

## O que já existia (não duplicado)

- ADPF: sessão 1 tid (present-submit), `reportActualWorkDuration` por
  frame (`runtime/src/native_call.c`), `RE2_ADPF=0` desliga.
- Affinity legacy com escape: big `{6,7,5}=0xe0`, little `{0..5,6}=0x7f`
  (G99), via `cpu_capacity` (`runtime/src/core.c`); guest workers
  irrestritos (`w64_thread_affinity_reset`); dynprio demote OFF
  (protect-only, `HP_DYNPRIO=1` bisect); áudio little+escape + nice.
- Spin: CS/SRW 64, evento 256/32, semáforo WFE ~250 µs (standby HW),
  SwitchToThread/Sleep(0) wave12 (pausa limitada + yield garantido),
  contadores spin acq/futex no profiler `[sys]`.
- DXVK compiler threads: default 2, env `HP_DXVK_ASYNC_THREADS`
  (ignorado em system_mali — corrigido no item 2).
- JIT precompile bg: little + nice 10 (boost: todos + nice 5).
- HLE fast já inline: QPC/QPF, TlsGet/Set, GetCurrentThreadId,
  GetTickCount/64/timeGetTime, Get/SetLastError, CS/SRW, Wake CV,
  SwitchToThread, mem*/strings/matemática/rand (`core.c` classify +
  `w64_jit.c`).
- Memshed: steps reais + trim-trigger + heap purge/malloc_trim
  (`android_main.c`, `io_cache.c`); madvise existente: `MADV_DONTNEED`
  no decommit guest (`k32_sync.c`), `WILLNEED/SEQUENTIAL` nos módulos,
  `MADV_HUGEPAGE` na arena JIT. Madvise em chunk de heap do Scudo não
  é seguro — não feito.
- Shadow LOW no mali_defaults + auditoria FP16 gated com evidência
  (0.5.24); NPE guards `[npe-guard]` (0.5.23/24). Sem mudança aqui.

## Itens (um commit local cada)

1. `3da8f3d` ADPF multi gated `HP_ADPF_MULTI=1`: `APerformanceHint_setThreads`
   (API 33+, dlsym; ausente = single-tid) com protected
   (game-main+present-submit) + workers RE Engine do registry dynprio,
   cap 32, refresh 2 s. Compiler DXVK fora: tids internos ao plugin,
   não expostos (não inventar via /proc). Risco: boost em ~25 workers
   = calor A55. Log: `[adpf] session active ... multi=...`,
   `[adpf] multi setThreads n=.. rc=..`.
2. `84ce503` Topologia gated `HP_TOPO=1`: big `0xc0`, workers/JIT-bg
   `0x3c`, áudio/IO `0x03` (G99, derivado de `cpu_capacity`,
   intersectado com cpuset). Guest/tp workers só sob `HP_TOPO=1`.
   Compiler threads: env vence também em system_mali + log
   `[dxvk] numCompilerThreads=.. source=..`; default segue 2
   (=3 via env; conf é boot-time, "só em loading" não é chaveável
   daqui; afinidade dos compiler threads é interna ao DXVK).
   Risco: máscara dura prende classe em cluster saturado.
   Log: `[affinity] role=.. mask=.. topo=on(HP_TOPO=1)`.
3. `7b6a0fc` Spin cap gated `HP_SPIN32=1` (CS/SRW/evento → 32 antes do
   futex existente; WFE do semáforo intacto) + uclamp gated
   `HP_UCLAMP=1` (`sched_setattr` util_min 768, `HP_UCLAMP_MIN`
   clamp 0..1024, best-effort com log de errno; Android pode negar).
   Logs: `[spin] cap=..`, `[uclamp] workers util_min=.. rc=.. errno=..`.
4. Suspeitas tela-preta — **não religadas**: `W64_JIT_DEEP` default off
   (`jit/src/lower.rs:119`), direct-link deep-gated (`arena.rs:31`),
   `HP_NEON_COPY/HP_IO_CACHE/HP_DIRCACHE=0` por default
   (`android_main.c` black_screen_suspects_defaults), cache v8
   (sem v9, sem apagar v5/v8). Bisect continua uma por vez via env.
5. Swapchain (autorização Eai 2026-12-17 20:27, só este ponto)
   `aa6e5b6`: cap image count 3 gated `HP_SWAPCHAIN_MAX3=1` no
   presenter DXVK 2.6.9 (`gfx/dxvk/prepare_269.py`), MAILBOX/seleção
   de present mode intactos, ResizeBuffers/resolução/SurfaceView
   intactos. Piso Vulkan respeitado: se `minImageCount > 3` o cap é
   pulado e logado (log antigo: image counts 7/8/8 — provável no-op
   neste aparelho; o log novo prova). Log sempre (criação da
   swapchain): `Presenter: swapchain image count min=.. requested=..
   final=.. max3=..`. Backends 1.9.2/1.10.3 não tocados.
6. HLE `f90eff8`: fast-paths novos espelhando semântica atual —
   GetCurrentProcessId (0x100), GetCurrentProcess (-1),
   GetCurrentThread (-2), FlsGet/SetValue, TryEnterCriticalSection
   (com mirrors guest). Kill-switch `HP_HLE_EXTRA=0`.
   Log: `[hle] extra fast-paths on/off ...`.

## Regras intactas (conferido no diff)

ResizeBuffers/resolução/SurfaceView/re7.exe intocados;
`samplerLodBias=0.00` (`lod_bias = 0.0`), `useEarlyDiscard=False` no
Mali, GPL off + `gplAsyncCache=False`, VRAM 1800,
`minSwapchainLatency=False` no Mali, ADPF/MP4/`mali_crash_log.txt`
intactos, suspeitas sem religar por padrão.

## Testes rodados (local, sem build APK)

- `tools/test_sched.c` (ASan/UBSan): gates, tids ADPF, máscaras
  0xc0/0x3c/0x03 + cpuset + homogêneo, spin32/uclamp parse,
  swapchain max3 (incl. min>3). PASS.
- Syntax-only host: `core.c`, `k32_sync.c`, `native_call.c`,
  `w64_jit.c` PASS. `android_main.c` não compila no host (SDL3
  ausente) — mudança é C trivial revisável no diff.
  `prepare_269.py` py_compile PASS + snippet C++ gerado compilado
  em mock. Rust (`precompile.rs`) sem cargo check local.
- `python3 tools/audit_clean_tree.py`: PASS (227 files).
- Prova de build continua sendo CI; teste no celular decide FPS.

## A/B sugerido (um por vez, via debug.re7recomp.env)

`HP_TOPO=1` → `HP_SPIN32=1` → `HP_ADPF_MULTI=1` → `HP_UCLAMP=1` →
`HP_SWAPCHAIN_MAX3=1` → `HP_DXVK_ASYNC_THREADS=3`. Conferir os logs
acima + spin acq/futex + fps/cpu/pres/mem do diagnóstico.
