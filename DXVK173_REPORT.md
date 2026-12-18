# Build 1.0.5 / code 77 — DXVK 1.7.3 oficial (opção de teste)

Base: `exp/integra-fila-0516` @ `c5a926a` (1.0.4/code 76, DXVK 3.1.1
local, não subiu — por isso o bump novo, version/code nunca reusados).
**Local, sem push, nada no repo público, sem release.** Upload só com
ordem explícita do Eai, depois da revisão independente.

Backend novo **opcional**: DXVK **1.7.3 upstream oficial**
(doitsujin/dxvk, tag `v1.7.3`, commit pinado
`b67639bdf044b8b4d946996efcad7b742090a5c9`, tag anotada
`6a77110cdcd5e72f1c334e94f9dc6f8bb3952ef5`, conferido com
`git ls-remote`). Padrão continua **3.2.1 + FristOneRR** (definitivo
6.0.4), fallback automático continua **pedido → 2.6.9 → 1.9.2**,
nenhum backend/driver removido, preset Mali intocado. Sem promessa de
FPS: a 1.7.3 é de 2020-12-02, **Vulkan mínimo 1.1** (`vkCreateInstance`
pede 1.1 e rejeita adapter < 1.1); valor é diagnóstico/comunidade
(ordem do Eai: colocar todas as versões mesmo demorando). Funcional só
após CI verde + teste no celular.

Valores travados: `useEarlyDiscard=False` **emitido também na 1.7.3**
(a chave `dxvk.useEarlyDiscard` existe nela, Tristate — correção à
premissa inicial da tarefa), `samplerLodBias=0.00` **não expressável**
na 1.7.3 (chave inexistente, sem controle equivalente — risco de
folhagem branca só neste backend opcional, ver §4), VRAM 1800, GPL/
async fora (sem chaves upstream; async não portado na v1), 5 flags
OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8` intocado,
ResizeBuffers/resolução/swapchain/`re7.exe` intocados (só o gate já
autorizado `HP_SWAPCHAIN_MAX3`, no mesmo ponto dos outros backends).

## 1) Fonte, graft, prepare, empacotamento

A 1.7.3 upstream é Win32/mingw pura: **não tem** `include/native`,
**não tem** `src/wsi`, não tem `.gitmodules` (`include/vulkan` e
`include/spirv` são arquivos planos na árvore) e o presenter Vulkan
dela é a **API antiga** (`PresenterSync` carrega fence,
`acquireNextImage(signal, fence, index)`, `presentImage(wait)`,
`getSyncSemaphores()`/`waitForFence()`), incompatível com o presenter
nativo do dxvk-native. Decisão: **manter presenter/swapchain 1.7.3
exatamente como upstream** e enxertar só a camada nativa do
dxvk-native pinado (`native-1.9.2b`,
`c8dc91fabd00cac11d697ccf07426e798393cd40`, o mesmo checkout de onde o
`prepare.py` monta o backend 1.9.2):

- `include/native/` inteiro (windows/directx/wsi headers);
- `src/wsi/wsi_{mode,monitor,presenter,window}.h` (funções livres
  `dxvk::wsi::` que o `hp_wsi_173.cpp` implementa, igual ao 1.9.2);
- `src/util/thread.h` (`dxvk::thread/mutex` = std quando não-Win32),
  `src/util/util_env.{h,cpp}` (ramos `DXVK_NATIVE`),
  `src/util/platform/{util_env_linux,util_luid_linux,util_string_linux,thread_native}.cpp`;
- arquivos nativos inteiros cuja interface não mudou 1.7.3→1.9.2:
  `src/util/util_monitor.{h,cpp}`, `src/dxgi/dxgi_swapchain.{h,cpp}`,
  `src/dxgi/dxgi_output.cpp` (header byte-idêntico),
  `src/dxgi/dxgi_monitor.{h,cpp}`, `src/d3d11/d3d11_include.h`
  (remove os typedefs fallback mingw<6 que os headers directx
  graftados já definem).
- **Não** graftados: `vulkan_presenter.{h,cpp}` (API nova incompatível)
  nem `dxvk_pipecache` (o da 1.7.3 já é o real).

Novos: `gfx/dxvk/prepare_173.py` (âncoras fatais, coleta todas as
falhas e sai sem escrever `PREPARE_173_SHA256`),
`gfx/dxvk/CMakeLists_173.txt` + `gfx/dxvk_173/CMakeLists.txt`,
`gfx/dxvk/hp_wsi_173.cpp` (= `hp_wsi.cpp` do 1.9.2 com
`g_generation = 0x4000`; 192=0x1000, 1103=0x3000, 269/271/311/321=
0x2000), `libhp_dxvk_173.so` em `android/native/CMakeLists.txt`,
`tools/fetch_deps.sh` (clone completo, checkout pinado, **sem
submodules**), `tools/build.sh` (prepare + shaders, gate por SHA),
`tools/build_android_so.sh` (target + cópia fatal se faltar) e gate no
CI (`.github/workflows/build-lazy-apk.yml` exige o .so no APK).

Shaders built-in da 1.7.3 ficam em `src/dxvk/shaders`,
`src/dxvk/hud/shaders` e **`src/dxgi/shaders`**
(`dxgi_presenter_frag/vert`, incluídos pelo `d3d11_swapchain.cpp`);
não existe `src/d3d11/shaders`. `gfx/dxvk/shaders.py` passou a tolerar
dirs ausentes e incluir `src/dxgi/shaders` (sem efeito nos outros
backends: nenhum deles tem esse dir; target Vulkan 1.1 já era o dele).
44 shaders no total.

Patches do `prepare_173.py` (mesmo espírito do `prepare.py`/1.9.2):
intrínsecos ARM64 (`util_bit.h`, `_mm_pause`→`yield`, `__m128` em
`util_vector.h`), `<utility>` central (`std::exchange` dependia do
`<windows.h>`), `HINSTANCE` no `windows_base.h` graftado, DLLEXPORT
como visibility, log → hook do host com dedup, logger único (fora o
`Logger::s_instance` do `dxgi_main.cpp`), hook de driver custom no
loader (`dxvkAndroidSetInstanceProcAddr`, PanVK/adrenotools),
presenter: `createSurface()` via `wsi::createSurface` mantendo a
checagem de suporte, geração de surface (recria surface/swapchain
quando a ANativeWindow muda), tolerância a `VK_SUBOPTIMAL_KHR`,
cap `HP_SWAPCHAIN_MAX3` em `pickImageCount` com log (pula se
`caps.minImageCount > 3`), frame-latency/eventos pelo runtime do host
(`hp_dxvk_sem_create(1,16)`, `hp_dxvk_event_set`,
`hp_dxvk_handle_close` com guarda, `HP_FRAME_LATENCY` mínimo,
`Win32Fence::setEvent` cobre o `Flush1`), `GetFrameStatistics` com
QPC real (`w64_qpc()`), chunk de memória 32 MiB
(`HP_DXVK_CHUNK_MB`) + liberar chunks vazios, OpenVR fora (glob +
registro), apitrace `GetModuleHandle` → false, `set_priority` dos
workers de state-cache fora (std::thread), caminhos wide de
log/config/state-cache estreitados, `GetCurrentThreadId` →
`this_thread::get_id()`, monitor padrão via WSI e evento de budget de
VRAM pelo host no `dxgi_adapter.cpp`.

VkPipelineCache persistente em **`dxvk173_cache/`** (nunca mistura com
269/271/311/321/1103/192): upstream 1.7.3 cria cache vazio a cada
launch; os sites graphics/compute já passavam `m_cache->handle()` e
os meta-pipelines passavam `VK_NULL_HANDLE` (blit/clear/copy/pack/
resolve, 5 sites). Patch igual ao do `prepare.py`: load/save do blob
`DXVK_STATE_CACHE_PATH/vk_pipeline.cache` (save atômico tmp+rename+
fsync, log com path/reason), `noteCompiled()` após compile
graphics/compute, save no destrutor e via `hp_dxvk_save_pipeline_cache`,
meta sites ligados por acessor global atômico do handle e **sweep
fatal** se sobrar `vkCreate*Pipelines` com `VK_NULL_HANDLE`.

Não portado na v1 (documentado, sem promessa): async pipeline
compilation (o patch dxvk-async do projeto; os workers de state-cache
upstream continuam pré-compilando), switches TBDR/render-pass/barrier
(`HP_DXVK_IMPLICIT_FLUSH=0` é setado no `android_main` e ignorado aqui,
igual 2.7.1/3.1.1), feature-level opcional Adreno, env de heap-budget,
guard de mega-CS, alpha=1 no present.

## 2) Seleção, fallback, log

- Launcher: ciclo `… → 2.7.1 → 3.1.1 → 1.7.3 (teste) → 1.9.2 …`,
  string `dxvk_173` nos 5 idiomas + `caption_dxvk` citando a 1.7.3
  como opção extra de teste. Default/preset inalterados; tamanho e
  limpeza de cache incluem `dxvk173_cache` (Launcher + AutoBackup +
  prefetch).
- Loader (`runtime/src/native_call.c`): ramo explícito
  **`"1.7.3"`/`"173"` → `libhp_dxvk_173.so` antes dos genéricos**
  (antes de 1.10/1.9/default 3.2.1, senão cairia no default em
  silêncio). Nunca `"1.7"` sozinho: uma futura 1.7.2 (`"1.7.2"`/
  `"172"`) não colide. Fallback pedido → 2.6.9 → 1.9.2 já genérico;
  o log `[dxvk-loader] requested/loaded` nomeia o backend que rodou,
  fallback nunca se mascara de 1.7.3.
- Identidade pelo nome **carregado** (`"1.7.3"`, parse antes de
  `"1.10"`/default 1.9.2), enum `DXVK_BACKEND_173=6`, `is_dxvk_173`;
  cache `dxvk173_cache` + `DXVK_STATE_CACHE_PATH` (sem
  `DXVK_SHADER_CACHE_PATH`, que não existe na 1.7.3); log
  `[dxvk] effective backend=1.7.3 …`.
- `vk_driver.cpp` e parse do pedido no `android_main.c`: 1.7.3 é
  Vulkan 1.1, **opt-out** do probe/downgrade de requisitos 3.x
  (lista known-other, igual 2.7.1; match completo `"1.7.3"`/`"173"`).

## 3) kfail470

**Não portado** (mesma decisão da 2.7.1): a 1.7.3 não tem
`formatsAreBufferCopyCompatible` (só 3.1.1/3.2.1); o formato
`DXGI_FORMAT_R11G11B10_FLOAT → VK_FORMAT_B10G11R11_UFLOAT_PACK32`
(`dxgi_format.cpp`) continua. Remapear para RGBA16F (4→8 B/texel) sem
auditar upload/readback/copyPacked seria chute. `android_main.c` loga
aviso quando 1.7.3+Mali+FristOneRR (o panic Kraid foi não-fatal na
sessão 6.0.4: Kraid off, jogo continuou). Gate do remap continua só
3.2.1/3.1.1.

## 4) Conf — só chaves existentes na 1.7.3

Inventário verificado no fonte v1.7.3 (`dxvk_options.cpp`,
`d3d11_options.cpp`, `dxgi_options.cpp`, `d3d11_device.cpp`):

- **Emitidas** (bloco comum + bloco 1.7.3): `d3d11.maxFeatureLevel =
  11_0` (existe, lida em `d3d11_device.cpp` — correção ao inventário
  inicial), `d3d11.maxTessFactor = 8`, `d3d11.relaxedBarriers`,
  `dxgi.maxFrameLatency`, `dxvk.numCompilerThreads`,
  `dxvk.useEarlyDiscard` (False no Mali, valor travado; fora do Mali
  segue `use_early_discard` como no 1.10.3),
  `d3d11.zeroInitWorkgroupMemory = False` (grafia da 1.7.3),
  Mali: `d3d11.samplerAnisotropy = 1` (override
  `HP_DXVK_SAMPLER_ANISO`), `d3d11.invariantPosition = False`
  (kill-switch `HP_DXVK_NO_INVPOS=0`, mesma semântica dos outros),
  VRAM `dxgi.maxDeviceMemory = 1800` + `dxgi.maxSharedMemory`
  768 Mali/1024 (só auto ou manual 1800, padrão dos outros blocos).
  System driver: `dxgi.nvapiHack = True` (controle real de vendor na
  1.7.3, default True upstream) e `dxgi.tearFree = False` no
  system_mali (chave real nela).
- **Não existem, não emitidas**: `d3d11.disableMsaa` (suprimida só
  para a 1.7.3 no bloco comum), `d3d11.samplerLodBias` (**sem
  controle equivalente — risco de folhagem branca só neste backend
  opcional; o valor travado 0.00 não é expressável aqui**),
  `d3d11.floatControls`, `d3d11.ignoreGraphicsBarriers`,
  `d3d11.forceSampleRateShading`, `dxvk/dxgi.hideNvidiaGpu`,
  `dxvk.enableAsync` e qualquer chave GPL/framePace/
  minSwapchainLatency/tilerMode/descriptor*. O log final de conf não
  afirma floatControls para a 1.7.3 e afirma useEarlyDiscard de
  verdade.

## 5) Riscos conhecidos

- **Vulkan 1.1**: driver/adapter abaixo de 1.1 é rejeitado pelo
  próprio DXVK; PanVK/FristOneRR/rc17 expõem bem mais que isso, mas
  extensões que a 1.7.3 espera de 2020 podem se comportar diferente
  no Mesa 27 — só o celular decide.
- **Sem disableMsaa/maxFeatureLevel de MSAA**: MSAA segue o pedido do
  jogo (custo TBDR se ele pedir MSAA); feature level capado em 11_0
  pela chave real.
- **Folhagem branca**: sem `samplerLodBias`, o bug corrigido na
  0.5.21 pode reaparecer só neste backend; `useEarlyDiscard=False`
  (a outra metade da correção) é emitido.
- **kfail470**: ver §3.
- Presenter antigo + graft nativo: a combinação nunca rodou; surface/
  swapchain seguem a semântica upstream 1.7.3 com os mesmos remendos
  Android do 1.9.2, mas é código novo na prática.

## 6) Testes locais (programador; CI é a prova de build)

- `prepare_173.py` contra a árvore real v1.7.3 pinada + dxvk-native
  pinado, modo fatal: **todas as âncoras casaram**, 44 shaders
  listados, sweep de pipeline-cache limpo (glslangValidator local é
  stub — só valida âncoras; CI compila os shaders de verdade).
- Syntax-check host (clang `-fsyntax-only`, defines/includes do CMake
  173) de **138 arquivos** (136 fontes do backend + `hp_wsi_173.cpp`
  + `hp_d3d11.cpp`): **138/138 limpos** (headers de shader stub
  locais; CI compila os shaders de verdade com glslangValidator).
  `shaders.py` rodado contra a árvore preparada: **44 shaders**
  (stub local de glslangValidator/spirv-val — só âncoras). CMake
  configura via `add_subdirectory` (caminho real do
  `gfx/dxvk_173`), 139 objetos no target `hp_dxvk_173`.
- Testes host C existentes: **16/17 PASS** com os comandos
  documentados nos cabeçalhos (audio_prio, drs_shadow, hotpath,
  io_cache com gnu11, lock_core com `hp_wave9.c`, sched,
  wave2/3/6/7/8/9/10/12/13, TestFpsMeter). `test_wave4` não compila
  com `-Werror` neste host por warning pré-existente em
  `runtime/include/cpu64.h:372` (sign-compare; arquivos não tocados
  por este trabalho) e **passa** sem o `-Werror`.
- `sh -n` nos 3 scripts alterados OK; strings XML válidas com
  paridade **430 chaves** nos 5 idiomas; `native_call.c` e
  `prefetch.c` syntax OK; `python3 tools/audit_clean_tree.py`:
  **AUDIT PASS**.
- Não rodado local (sem SDK/NDK/Java): APK, compilação Android
  completa, testes Java e `android_main.c` (sem headers SDL/Android
  locais) — CI/revisor/celular decidem. **Sem promessa de FPS nem de
  funcionamento.**
