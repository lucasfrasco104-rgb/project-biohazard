# Build 1.0.7 / code 79 — DXVK 1.5.5 oficial (opção de teste)

Base: `exp/integra-fila-0516` @ `265c562` (1.0.6/code 78, DXVK 1.7.2
local aprovada na revisão, não subiu — por isso o bump novo,
version/code nunca reusados). **Local, sem push, nada no repo
público, sem release.** Upload só com ordem explícita do Eai, depois
da revisão independente.

Backend novo **opcional**: DXVK **1.5.5 upstream oficial**
(doitsujin/dxvk, tag `v1.5.5`, commit pinado
`1e426cdb085f5f077753d80d13d8a97c9fbe3894`, tag anotada
`8f827408b3615c3acfed1059945641036d351a9d`, conferido com
`git ls-remote`, 2020-02-29). Padrão continua **3.2.1 + FristOneRR**
(definitivo 6.0.4), fallback automático continua **pedido → 2.6.9 →
1.9.2**, nenhum backend/driver removido (1.9.2, 1.10.3-async, 2.6.9,
3.2.1, 2.7.1, 3.1.1, 1.7.3 e 1.7.2 intactos), preset Mali intocado.
Sem promessa de FPS: a 1.5.5 é de 2020-02-29, **Vulkan mínimo 1.1**
(`vkCreateInstance` pede `VK_MAKE_VERSION(1,1,0)` e rejeita adapter
< 1.1, `dxvk_instance.cpp`), sem async/GPL/disableMsaa — o custo
esperado é **pior** que o das 1.7.x; valor é diagnóstico/comunidade
(ordem do Eai: colocar todas as versões mesmo demorando). Funcional
só após CI verde + teste no celular.

Valores travados: `useEarlyDiscard=False` **emitido também na 1.5.5**
(a chave `dxvk.useEarlyDiscard` existe nela, Tristate),
`samplerLodBias=0.00` **não expressável** na 1.5.5 (chave inexistente,
sem controle equivalente — risco de folhagem branca só neste backend
opcional, ver §4), VRAM 1800 (`dxgi.maxDeviceMemory` existe), GPL/
async fora (sem chaves upstream; async não portado), 5 flags OFF
(`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8` intocado,
ResizeBuffers/resolução/swapchain/`re7.exe` intocados (só o gate já
autorizado `HP_SWAPCHAIN_MAX3`, no mesmo ponto dos outros backends).

## 1) Fonte, graft, prepare, empacotamento

Mesma receita das 1.7.x aprovadas (ver `DXVK172_REPORT.md`): a 1.5.5
upstream é Win32/mingw pura (sem `include/native`, sem `src/wsi`,
sem `.gitmodules`, **sem `util_monitor`** — ele chegou com a camada
nativa) e o presenter Vulkan dela é a **API antiga** (fence-carrying
`PresenterSync`), incompatível com o presenter nativo do
dxvk-native. Decisão: **manter presenter/swapchain 1.5.5 exatamente
como upstream** e enxertar só a camada nativa do dxvk-native pinado
(`native-1.9.2b`, `c8dc91fabd00cac11d697ccf07426e798393cd40`):
`include/native/` inteiro, `src/wsi/wsi_{mode,monitor,presenter,
window}.h`, `src/util/thread.h`, `src/util/util_env.{h,cpp}`,
`src/util/platform/*_linux.cpp` + `thread_native.cpp`, e os arquivos
nativos inteiros de interface inalterada (`util_monitor.{h,cpp}`,
`dxgi_swapchain.{h,cpp}`, `dxgi_monitor.{h,cpp}`,
`d3d11_include.h`). **Diferença para as 1.7.x:** `dxgi_output.h`
também é graftado, porque o `dxgi_output.cpp` nativo implementa
`IDXGIOutput6` e a 1.5.5 só declara `IDXGIOutput5` (nas 1.7.x o
header já era byte-idêntico ao nativo); o único chamador 1.5.5,
`dxgi_adapter.cpp`, só constrói `DxgiOutput` e devolve como
`IDXGIOutput*`. **Não** graftados: `vulkan_presenter.{h,cpp}` nem
`dxvk_pipecache`.

Novos: `gfx/dxvk/prepare_155.py` (âncoras fatais, coleta todas as
falhas e sai sem escrever `PREPARE_155_SHA256`; derivado do
`prepare_172.py` com as adaptações abaixo),
`gfx/dxvk/CMakeLists_155.txt` + `gfx/dxvk_155/CMakeLists.txt`,
`gfx/dxvk/hp_wsi_155.cpp` (= `hp_wsi_172.cpp` com
`g_generation = 0x6000`; 192=0x1000, 269/271/311/321=0x2000,
1103=0x3000, 173=0x4000, 172=0x5000 — sem colisão),
`libhp_dxvk_155.so` em `android/native/CMakeLists.txt`,
`tools/fetch_deps.sh` (clone completo, checkout pinado, **sem
submodules**), `tools/build.sh` (prepare + shaders, gate por SHA),
`tools/build_android_so.sh` (target + cópia fatal se faltar) e gate
no CI (`.github/workflows/build-lazy-apk.yml` exige o .so no APK).

Shaders built-in da 1.5.5 nos mesmos dirs das 1.7.x
(`src/dxvk/shaders`, `src/dxvk/hud/shaders`, `src/dxgi/shaders`);
`gfx/dxvk/shaders.py` inalterado. 44 shaders no total.

Adaptações do `prepare_155.py` em relação ao `prepare_172.py`
(todas verificadas contra a árvore real v1.5.5 pinada):

- **Sem `sync_recursive`** na 1.5.5 (chegou depois): o único
  `GetCurrentThreadId` da árvore compilada é o mutex D3D10
  (`d3d10_multithread.cpp`) → `dxvk::this_thread::get_id()`.
- **Caminhos já estreitos**: state-cache/log/config/dump de shader
  já são `std::string` na 1.5.5 (os `std::wstring` vieram depois),
  então não há narrowing nem overload `str::tows` a adicionar.
- **Budget de VRAM é `E_NOTIMPL`** upstream na 1.5.5 (sem thread de
  evento/`SetEvent` no `dxgi_adapter.cpp`): sem patch de evento do
  host ali; só o monitor padrão via WSI graftado.
- **Sem bloco winevulkan** no presenter 1.5.5: o
  `fullScreenExclusive = false` é forçado direto no ctor do
  presenter (mesmo estado final das 1.7.x).
- **Spinlock sem `_mm_pause`** (loop try_lock/yield): sem patch
  ARM64 ali. Âncoras menores: espaçamento do `std::cerr` no log,
  linha em branco no `dxvk_pipecache.cpp`, include do
  `sync_signal_win32.h` (`sync_signal.h`, não `com_include.h`).
- **`dxgi_include.h` da 1.5.5** inclui `<dxgi1_5.h>` e não inclui
  `util_monitor.h`: o prepare troca para `<dxgi1_6.h>` (o
  `dxgi_output` graftado implementa `IDXGIOutput6`) e adiciona o
  include do `util_monitor.h` graftado (declara
  `GetWindowClientSize`, usado pelo `d3d11_device.cpp` 1.5.5) —
  espelhando o `dxgi_include.h` do dxvk-native. Sem isso, 7
  arquivos falhavam no syntax-check host.

Restante dos patches idêntico ao `prepare_172.py`: intrínsecos
ARM64, `<utility>` central, `HINSTANCE`, DLLEXPORT como visibility,
log → hook do host com dedup, logger único, hook de driver custom
no loader, `createSurface()` via `wsi::createSurface` mantendo a
checagem de suporte, geração de surface, tolerância a
`VK_SUBOPTIMAL_KHR`, cap `HP_SWAPCHAIN_MAX3` em `pickImageCount`
com log, frame-latency/eventos pelo runtime do host,
`GetFrameStatistics` com QPC real, chunk de memória 32 MiB +
liberar chunks vazios, OpenVR fora, apitrace `GetModuleHandle` →
false, `set_priority` dos workers fora, monitor padrão via WSI.

VkPipelineCache persistente em **`dxvk155_cache/`** (nunca mistura
com 172/173/269/271/311/321/1103/192): mesmo patch do
`prepare_172.py` (load/save do blob
`DXVK_STATE_CACHE_PATH/vk_pipeline.cache`, save atômico
tmp+rename+fsync, `noteCompiled()`, save no destrutor e via
`hp_dxvk_save_pipeline_cache`, meta-pipelines ligados pelo acessor
global e **sweep fatal** se sobrar `vkCreate*Pipelines` com
`VK_NULL_HANDLE`).

Não portado (documentado, sem promessa): async pipeline
compilation, switches TBDR/render-pass/barrier
(`HP_DXVK_IMPLICIT_FLUSH=0` é setado no `android_main` e ignorado
aqui, igual 1.7.x/2.7.1/3.1.1), feature-level opcional Adreno, env
de heap-budget, guard de mega-CS, alpha=1 no present.

## 2) Seleção, fallback, log

- Launcher: ciclo `… → 1.7.3 (teste) → 1.7.2 (teste) → 1.5.5
  (teste) → 1.9.2 …`, string `dxvk_155` nos 5 idiomas +
  `caption_dxvk` citando a 1.5.5 como opção extra de teste.
  Default/preset inalterados; tamanho e limpeza de cache incluem
  `dxvk155_cache` (Launcher + AutoBackup + prefetch).
- Loader (`runtime/src/native_call.c`): ramo explícito
  **`"1.5.5"`/`"155"` → `libhp_dxvk_155.so` antes dos genéricos**
  (logo depois do ramo 1.7.2, antes de 1.10/1.9/default 3.2.1,
  senão cairia no default em silêncio). Nunca `"1.5"` sozinho.
  Fallback pedido → 2.6.9 → 1.9.2 já genérico; o log
  `[dxvk-loader] requested/loaded` nomeia o backend que rodou,
  fallback nunca se mascara de 1.5.5.
- Identidade pelo nome **carregado** (`"1.5.5"`, parse antes de
  `"1.10"`/default 1.9.2), enum `DXVK_BACKEND_155=8`,
  `is_dxvk_155`; cache `dxvk155_cache` + `DXVK_STATE_CACHE_PATH`
  (sem `DXVK_SHADER_CACHE_PATH`, que não existe na 1.5.5); log
  `[dxvk] effective backend=1.5.5 …`.
- `vk_driver.cpp` e parse do pedido no `android_main.c`: 1.5.5 é
  Vulkan 1.1, **opt-out** do probe/downgrade de requisitos 3.x
  (lista known-other, igual 1.7.x; match completo
  `"1.5.5"`/`"155"`).

## 3) kfail470

**Não portado** (mesma decisão das 1.7.x/2.7.1): a 1.5.5 não tem
`formatsAreBufferCopyCompatible` (só 3.1.1/3.2.1; grep zero no
fonte v1.5.5); o formato
`DXGI_FORMAT_R11G11B10_FLOAT → VK_FORMAT_B10G11R11_UFLOAT_PACK32`
(`dxgi_format.cpp`) continua. Remapear para RGBA16F (4→8 B/texel)
sem auditar upload/readback/copyPacked seria chute.
`android_main.c` loga aviso quando 1.5.5+Mali+FristOneRR (o panic
Kraid foi não-fatal na sessão 6.0.4: Kraid off, jogo continuou).
Gate do remap continua só 3.2.1/3.1.1.

## 4) Conf — só chaves existentes na 1.5.5

Inventário verificado no fonte v1.5.5: `dxvk_options.cpp` e
`dxgi_options.cpp` são **byte-idênticos** entre v1.5.5 e v1.7.2
(`diff -q` nos dois); `d3d11_options.cpp` difere **só** pela linha
que lê `dxgi.tearFree` (presente na 1.7.2, ausente na 1.5.5), e
`d3d11.maxFeatureLevel` é lida em `d3d11_device.cpp` nas duas. Por
isso a 1.5.5 **compartilha o bloco de conf das 1.7.x** no
`android_main.c` (`is_dxvk_legacy = is_dxvk_17x || is_dxvk_155`),
com cache e nomes de log separados por backend
(`dxvk_loaded_name`). Comportamento das 1.7.x não muda: mesmas
chaves, mesmos valores. **Única exceção:** a emissão de tearFree no
modo system_mali continua gated só em `is_dxvk_17x` — na 1.5.5 não
existe `dxgi.tearFree` nem `dxvk.tearFree` (grep zero), então nada
é emitido para ela.

- **Emitidas** (bloco comum + bloco legacy): `d3d11.maxFeatureLevel
  = 11_0`, `d3d11.maxTessFactor = 8`, `d3d11.relaxedBarriers`,
  `dxgi.maxFrameLatency`, `dxvk.numCompilerThreads`,
  `dxvk.useEarlyDiscard` (False no Mali, valor travado; fora do
  Mali segue `use_early_discard` como no 1.10.3),
  `d3d11.zeroInitWorkgroupMemory = False` (grafia da 1.5.5), Mali:
  `d3d11.samplerAnisotropy = 1` (override `HP_DXVK_SAMPLER_ANISO`),
  `d3d11.invariantPosition = False` (kill-switch
  `HP_DXVK_NO_INVPOS=0`), VRAM `dxgi.maxDeviceMemory = 1800` +
  `dxgi.maxSharedMemory` 768 Mali/1024 (só auto ou manual 1800).
  System driver: `dxgi.nvapiHack = True` (chave real nela);
  tearFree **não** emitido (ver acima).
- **Não existem, não emitidas** (grep zero no fonte v1.5.5):
  `d3d11.disableMsaa` (suprimida para legacy no bloco comum),
  `d3d11.samplerLodBias` (**sem controle equivalente — risco de
  folhagem branca só neste backend opcional; o valor travado 0.00
  não é expressável aqui**), `d3d11.floatControls`,
  `d3d11.ignoreGraphicsBarriers`, `d3d11.forceSampleRateShading`,
  `dxvk/dxgi.hideNvidiaGpu`, `dxvk/dxgi.tearFree`,
  `dxvk.enableAsync` e qualquer chave
  GPL/framePace/minSwapchainLatency/tilerMode/descriptor*. O log
  final de conf não afirma floatControls para a 1.5.5 e afirma
  useEarlyDiscard de verdade.

## 5) Riscos conhecidos

- **Vulkan 1.1 + código de 2020-02**: driver/adapter abaixo de 1.1
  é rejeitado pelo próprio DXVK; PanVK/FristOneRR/rc17 expõem bem
  mais que isso, mas extensões/comportamentos que a 1.5.5 espera
  podem diferir no Mesa 27 — só o celular decide. É o backend mais
  antigo da fila: custo esperado pior que as 1.7.x (sem async, sem
  disableMsaa, presenter/swapchain de 2020).
- **Sem disableMsaa**: MSAA segue o pedido do jogo (custo TBDR se
  ele pedir MSAA); feature level capado em 11_0 pela chave real.
- **Folhagem branca**: sem `samplerLodBias`, o bug corrigido na
  0.5.21 pode reaparecer só neste backend; `useEarlyDiscard=False`
  (a outra metade da correção) é emitido.
- **kfail470**: ver §3.
- **Budget de VRAM `E_NOTIMPL`**: se o jogo registrar notificação
  de budget, recebe erro (upstream 1.5.5), sem evento — diferente
  das 1.7.x, onde o evento vai pelo runtime do host.
- Presenter antigo + graft nativo (incl. `dxgi_output.h`
  IDXGIOutput6 sobre base 1.5.5): a combinação nunca rodou nesta
  versão; surface/swapchain seguem a semântica upstream 1.5.5 com
  os mesmos remendos Android do 1.9.2/1.7.x, mas é código novo na
  prática.

## 6) Testes locais (programador; CI é a prova de build)

- Pin conferido com `git ls-remote` (tag anotada
  `8f827408…` → commit `1e426cdb…`).
- `prepare_155.py` contra a árvore real v1.5.5 pinada +
  dxvk-native pinado, modo fatal: **todas as âncoras casaram**
  (2 falhas na primeira rodada — include do
  `sync_signal_win32.h` e linha em branco do `dxvk_pipecache.cpp`
  — corrigidas e rerodado limpo), sweep de pipeline-cache limpo.
  `shaders.py` contra a árvore preparada: **44 shaders** (stub
  local de glslangValidator/spirv-val — só âncoras; CI compila os
  shaders de verdade).
- Syntax-check host (clang `-fsyntax-only`, defines/includes do
  CMake 155) dos **138 arquivos** do target (136 fontes do backend
  + `hp_wsi_155.cpp` + `hp_d3d11.cpp`): **138/138 limpos**
  (headers de shader stub locais; CI compila os shaders de verdade
  com glslangValidator). CMake configura via `add_subdirectory`
  (caminho real do `gfx/dxvk_155`), 138 objetos no target
  `hp_dxvk_155` (1.7.2 tinha 139; a diferença é o
  `sync_recursive.cpp`, que não existe na 1.5.5).
- Testes host C existentes (`tools/test_*.c`, comando genérico
  gnu11 + fontes extras onde o teste pede): **15/16 PASS**;
  `test_wave7` é flaky na asserção de concorrência
  (`g_max_active == 1`: falhou 2 de 3 reruns, passou 1) — código
  não tocado por este trabalho, pré-existente.
- `sh -n` nos 3 scripts alterados OK; strings XML válidas com
  paridade **432 chaves** nos 5 idiomas; `native_call.c` syntax
  OK; `python3 tools/audit_clean_tree.py`:
  **AUDIT PASS (283 files clean)**.
- Não rodado local (sem SDK/NDK/Java): APK, compilação Android
  completa, testes Java e `android_main.c` (sem headers
  SDL/Android locais) — CI/revisor/celular decidem. **Sem promessa
  de FPS nem de funcionamento.**
