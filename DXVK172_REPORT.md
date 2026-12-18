# Build 1.0.6 / code 78 — DXVK 1.7.2 oficial (opção de teste)

Base: `exp/integra-fila-0516` @ `e22e6fe` (1.0.5/code 77, DXVK 1.7.3
local aprovada na revisão, não subiu — por isso o bump novo,
version/code nunca reusados). **Local, sem push, nada no repo
público, sem release.** Upload só com ordem explícita do Eai, depois
da revisão independente.

Backend novo **opcional**: DXVK **1.7.2 upstream oficial**
(doitsujin/dxvk, tag `v1.7.2`, commit pinado
`7b9644f355428a07c42b94d6260ed8c3a09e6683`, tag anotada
`f60b66407e69b5f47461f250352697ccd9bdd0be`, conferido com
`git ls-remote`, 2020-10-07). Padrão continua **3.2.1 + FristOneRR**
(definitivo 6.0.4), fallback automático continua **pedido → 2.6.9 →
1.9.2**, nenhum backend/driver removido (1.9.2, 1.10.3-async, 2.6.9,
3.2.1, 2.7.1, 3.1.1 e 1.7.3 intactos), preset Mali intocado. Sem
promessa de FPS: a 1.7.2 é de 2020-10-07, **Vulkan mínimo 1.1**
(`vkCreateInstance` pede `VK_MAKE_VERSION(1,1,0)` e rejeita adapter
< 1.1, `dxvk_instance.cpp`); valor é diagnóstico/comunidade (ordem do
Eai: colocar todas as versões mesmo demorando). Funcional só após CI
verde + teste no celular.

Valores travados: `useEarlyDiscard=False` **emitido também na 1.7.2**
(a chave `dxvk.useEarlyDiscard` existe nela, Tristate),
`samplerLodBias=0.00` **não expressável** na 1.7.2 (chave inexistente,
sem controle equivalente — risco de folhagem branca só neste backend
opcional, ver §4), VRAM 1800, GPL/async fora (sem chaves upstream;
async não portado), 5 flags OFF (`W64_JIT_DEEP`,
`W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`, `HP_DIRCACHE`, `HP_IO_CACHE`),
cache `re2jit-v8` intocado, ResizeBuffers/resolução/swapchain/
`re7.exe` intocados (só o gate já autorizado `HP_SWAPCHAIN_MAX3`, no
mesmo ponto dos outros backends).

## 1) Fonte, graft, prepare, empacotamento

Mesma receita da 1.7.3 aprovada (ver `DXVK173_REPORT.md`): a 1.7.2
upstream é Win32/mingw pura (sem `include/native`, sem `src/wsi`, sem
`.gitmodules`) e o presenter Vulkan dela é a **API antiga**
(fence-carrying `PresenterSync`), incompatível com o presenter nativo
do dxvk-native. Decisão: **manter presenter/swapchain 1.7.2
exatamente como upstream** e enxertar só a camada nativa do
dxvk-native pinado (`native-1.9.2b`,
`c8dc91fabd00cac11d697ccf07426e798393cd40`): `include/native/`
inteiro, `src/wsi/wsi_{mode,monitor,presenter,window}.h`,
`src/util/thread.h`, `src/util/util_env.{h,cpp}`,
`src/util/platform/*_linux.cpp` + `thread_native.cpp`, e os arquivos
nativos inteiros de interface inalterada (`util_monitor.{h,cpp}`,
`dxgi_swapchain.{h,cpp}`, `dxgi_output.cpp` — header
`dxgi_output.h` byte-idêntico entre v1.7.2 e dxvk-native, conferido
com `diff -q` —, `dxgi_monitor.{h,cpp}`, `d3d11_include.h`).
**Não** graftados: `vulkan_presenter.{h,cpp}` nem `dxvk_pipecache`.

Novos: `gfx/dxvk/prepare_172.py` (âncoras fatais, coleta todas as
falhas e sai sem escrever `PREPARE_172_SHA256`; derivado do
`prepare_173.py` trocando versão/pin/cache — **todas as âncoras
casaram de primeira contra a árvore real v1.7.2 pinada**, nenhuma
âncora precisou de adaptação), `gfx/dxvk/CMakeLists_172.txt` +
`gfx/dxvk_172/CMakeLists.txt`, `gfx/dxvk/hp_wsi_172.cpp` (=
`hp_wsi_173.cpp` com `g_generation = 0x5000`; 192=0x1000,
269/271/311/321=0x2000, 1103=0x3000, 173=0x4000 — sem colisão),
`libhp_dxvk_172.so` em `android/native/CMakeLists.txt`,
`tools/fetch_deps.sh` (clone completo, checkout pinado, **sem
submodules**), `tools/build.sh` (prepare + shaders, gate por SHA),
`tools/build_android_so.sh` (target + cópia fatal se faltar) e gate
no CI (`.github/workflows/build-lazy-apk.yml` exige o .so no APK).

Shaders built-in da 1.7.2 nos mesmos dirs da 1.7.3
(`src/dxvk/shaders`, `src/dxvk/hud/shaders`, `src/dxgi/shaders`);
`gfx/dxvk/shaders.py` inalterado (já tolerava dirs ausentes e incluía
`src/dxgi/shaders`). 44 shaders no total.

Patches do `prepare_172.py`: idênticos aos do `prepare_173.py`
(intrínsecos ARM64, `<utility>` central, `HINSTANCE`, DLLEXPORT como
visibility, log → hook do host com dedup, logger único, hook de
driver custom no loader, `createSurface()` via `wsi::createSurface`
mantendo a checagem de suporte, geração de surface, tolerância a
`VK_SUBOPTIMAL_KHR`, cap `HP_SWAPCHAIN_MAX3` em `pickImageCount` com
log, frame-latency/eventos pelo runtime do host, `GetFrameStatistics`
com QPC real, chunk de memória 32 MiB + liberar chunks vazios, OpenVR
fora, apitrace `GetModuleHandle` → false, `set_priority` dos workers
fora, caminhos wide estreitados, `GetCurrentThreadId` →
`this_thread::get_id()`, monitor padrão via WSI, evento de budget de
VRAM pelo host).

VkPipelineCache persistente em **`dxvk172_cache/`** (nunca mistura com
173/269/271/311/321/1103/192): mesmo patch do `prepare_173.py`
(load/save do blob `DXVK_STATE_CACHE_PATH/vk_pipeline.cache`, save
atômico tmp+rename+fsync, `noteCompiled()`, save no destrutor e via
`hp_dxvk_save_pipeline_cache`, meta-pipelines ligados pelo acessor
global e **sweep fatal** se sobrar `vkCreate*Pipelines` com
`VK_NULL_HANDLE`).

Não portado (documentado, sem promessa): async pipeline compilation,
switches TBDR/render-pass/barrier (`HP_DXVK_IMPLICIT_FLUSH=0` é setado
no `android_main` e ignorado aqui, igual 1.7.3/2.7.1/3.1.1),
feature-level opcional Adreno, env de heap-budget, guard de mega-CS,
alpha=1 no present.

## 2) Seleção, fallback, log

- Launcher: ciclo `… → 3.1.1 → 1.7.3 (teste) → 1.7.2 (teste) → 1.9.2
  …`, string `dxvk_172` nos 5 idiomas + `caption_dxvk` citando a
  1.7.2 como opção extra de teste. Default/preset inalterados;
  tamanho e limpeza de cache incluem `dxvk172_cache` (Launcher +
  AutoBackup + prefetch).
- Loader (`runtime/src/native_call.c`): ramo explícito
  **`"1.7.2"`/`"172"` → `libhp_dxvk_172.so` antes dos genéricos**
  (logo depois do ramo 1.7.3, antes de 1.10/1.9/default 3.2.1, senão
  cairia no default em silêncio). Nunca `"1.7"` sozinho: 1.7.2 e 1.7.3
  não colidem. Fallback pedido → 2.6.9 → 1.9.2 já genérico; o log
  `[dxvk-loader] requested/loaded` nomeia o backend que rodou,
  fallback nunca se mascara de 1.7.2.
- Identidade pelo nome **carregado** (`"1.7.2"`, parse antes de
  `"1.10"`/default 1.9.2, sem casar o ramo `"1.7.3"`), enum
  `DXVK_BACKEND_172=7`, `is_dxvk_172`; cache `dxvk172_cache` +
  `DXVK_STATE_CACHE_PATH` (sem `DXVK_SHADER_CACHE_PATH`, que não
  existe na 1.7.2); log `[dxvk] effective backend=1.7.2 …`.
- `vk_driver.cpp` e parse do pedido no `android_main.c`: 1.7.2 é
  Vulkan 1.1, **opt-out** do probe/downgrade de requisitos 3.x (lista
  known-other, igual 1.7.3; match completo `"1.7.2"`/`"172"`).

## 3) kfail470

**Não portado** (mesma decisão da 1.7.3/2.7.1): a 1.7.2 não tem
`formatsAreBufferCopyCompatible` (só 3.1.1/3.2.1); o formato
`DXGI_FORMAT_R11G11B10_FLOAT → VK_FORMAT_B10G11R11_UFLOAT_PACK32`
(`dxgi_format.cpp`) continua. Remapear para RGBA16F (4→8 B/texel) sem
auditar upload/readback/copyPacked seria chute. `android_main.c` loga
aviso quando 1.7.2+Mali+FristOneRR (o panic Kraid foi não-fatal na
sessão 6.0.4: Kraid off, jogo continuou). Gate do remap continua só
3.2.1/3.1.1.

## 4) Conf — só chaves existentes na 1.7.2

Inventário verificado no fonte v1.7.2: `dxvk_options.cpp`,
`d3d11_options.cpp` e `dxgi_options.cpp` são **byte-idênticos** entre
v1.7.2 e v1.7.3 (`diff -q` nos três), e `d3d11.maxFeatureLevel` é
lida em `d3d11_device.cpp` nas duas. Por isso 1.7.2 e 1.7.3
**compartilham o mesmo bloco de conf** no `android_main.c`
(`is_dxvk_17x = is_dxvk_173 || is_dxvk_172`), com cache e nomes de log
separados por backend (`dxvk_loaded_name`). Comportamento da 1.7.3
não muda: mesmas chaves, mesmos valores; só os logs dela agora usam
`%s` com o nome carregado.

- **Emitidas** (bloco comum + bloco 1.7.x): `d3d11.maxFeatureLevel =
  11_0`, `d3d11.maxTessFactor = 8`, `d3d11.relaxedBarriers`,
  `dxgi.maxFrameLatency`, `dxvk.numCompilerThreads`,
  `dxvk.useEarlyDiscard` (False no Mali, valor travado; fora do Mali
  segue `use_early_discard` como no 1.10.3),
  `d3d11.zeroInitWorkgroupMemory = False` (grafia da 1.7.2), Mali:
  `d3d11.samplerAnisotropy = 1` (override `HP_DXVK_SAMPLER_ANISO`),
  `d3d11.invariantPosition = False` (kill-switch
  `HP_DXVK_NO_INVPOS=0`), VRAM `dxgi.maxDeviceMemory = 1800` +
  `dxgi.maxSharedMemory` 768 Mali/1024 (só auto ou manual 1800).
  System driver: `dxgi.nvapiHack = True` e `dxgi.tearFree = False` no
  system_mali (chaves reais nela).
- **Não existem, não emitidas** (grep zero no fonte v1.7.2):
  `d3d11.disableMsaa` (suprimida para 1.7.x no bloco comum),
  `d3d11.samplerLodBias` (**sem controle equivalente — risco de
  folhagem branca só neste backend opcional; o valor travado 0.00 não
  é expressável aqui**), `d3d11.floatControls`,
  `d3d11.ignoreGraphicsBarriers`, `d3d11.forceSampleRateShading`,
  `dxvk/dxgi.hideNvidiaGpu`, `dxvk.enableAsync` e qualquer chave
  GPL/framePace/minSwapchainLatency/tilerMode/descriptor*. O log final
  de conf não afirma floatControls para a 1.7.2 e afirma
  useEarlyDiscard de verdade.

## 5) Riscos conhecidos

- **Vulkan 1.1**: driver/adapter abaixo de 1.1 é rejeitado pelo
  próprio DXVK; PanVK/FristOneRR/rc17 expõem bem mais que isso, mas
  extensões que a 1.7.2 espera de 2020 podem se comportar diferente
  no Mesa 27 — só o celular decide.
- **Sem disableMsaa**: MSAA segue o pedido do jogo (custo TBDR se ele
  pedir MSAA); feature level capado em 11_0 pela chave real.
- **Folhagem branca**: sem `samplerLodBias`, o bug corrigido na
  0.5.21 pode reaparecer só neste backend; `useEarlyDiscard=False`
  (a outra metade da correção) é emitido.
- **kfail470**: ver §3.
- Presenter antigo + graft nativo: a combinação nunca rodou nesta
  versão; surface/swapchain seguem a semântica upstream 1.7.2 com os
  mesmos remendos Android do 1.9.2/1.7.3, mas é código novo na
  prática.

## 6) Testes locais (programador; CI é a prova de build)

- `prepare_172.py` contra a árvore real v1.7.2 pinada + dxvk-native
  pinado, modo fatal: **todas as âncoras casaram**, sweep de
  pipeline-cache limpo. `shaders.py` contra a árvore preparada:
  **44 shaders** (stub local de glslangValidator/spirv-val — só
  âncoras; CI compila os shaders de verdade).
- Syntax-check host (clang `-fsyntax-only`, defines/includes do CMake
  172) de **138 arquivos** (136 fontes do backend + `hp_wsi_172.cpp`
  + `hp_d3d11.cpp`): **138/138 limpos** (headers de shader stub
  locais; CI compila os shaders de verdade com glslangValidator).
  CMake configura via `add_subdirectory` (caminho real do
  `gfx/dxvk_172`), 139 objetos no target `hp_dxvk_172`.
- Testes host C existentes: **16/17 PASS** com os comandos
  documentados nos cabeçalhos (audio_prio, drs_shadow, hotpath,
  io_cache com gnu11, lock_core com `hp_wave9.c`, sched,
  wave2/3/6/7/8/9/10/12/13, TestFpsMeter). `test_wave4` não compila
  com `-Werror` neste host por warning pré-existente em
  `runtime/include/cpu64.h:372` (sign-compare; arquivos não tocados
  por este trabalho) e **passa** sem o `-Werror`.
- `sh -n` nos 3 scripts alterados OK; strings XML válidas com
  paridade **431 chaves** nos 5 idiomas; `native_call.c` e
  `prefetch.c` syntax OK; `python3 tools/audit_clean_tree.py`:
  **AUDIT PASS (278 files clean)**.
- Não rodado local (sem SDK/NDK/Java): APK, compilação Android
  completa, testes Java e `android_main.c` (sem headers SDL/Android
  locais) — CI/revisor/celular decidem. **Sem promessa de FPS nem de
  funcionamento.**
