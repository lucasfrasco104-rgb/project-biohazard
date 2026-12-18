# Build 1.0.3 / code 75 — DXVK 2.7.1 oficial (opção de teste)

Base: `exp/integra-fila-0516` @ `94a95da` (1.0.2/code 74, já
disparada na run 50386789409 antes do stop do Eai — por isso o bump
novo, version/code nunca reusados). **Local, sem push, nada no repo
público, sem release.** Upload só com ordem explícita do Eai, depois
da revisão independente.

Backend novo **opcional**: DXVK **2.7.1 upstream oficial**
(doitsujin/dxvk, tag `v2.7.1`, commit pinado
`c3dd74be6baec53786d4e064a572185b70347a17`, tag anotada
`ab3631f80d9cd493676d4342bf614028c72e7484`, conferido com
`git ls-remote`). Padrão continua **3.2.1 + FristOneRR** (definitivo
6.0.4), fallback automático continua **2.6.9 → 1.9.2**, nenhum
backend/driver removido, preset Mali intocado. Sem promessa de FPS:
funcional só após CI verde + teste no celular do Eai.

Valores travados intactos: `samplerLodBias=0.00` (emitido também na
2.7.1), `useEarlyDiscard=False` (2.6.9; chave inexistente na 2.7.1
upstream — não emitida, ver abaixo), VRAM 1800, GPL off, 5 flags
OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8` intocado,
ResizeBuffers/resolução/swapchain/`re7.exe` intocados (só o gate já
autorizado `HP_SWAPCHAIN_MAX3`, mesmo da 2.6.9/3.2.1).

## 1) Fonte, prepare, empacotamento

Mesmo padrão dos outros backends (compilar da fonte pinada):
`tools/fetch_deps.sh` clona doitsujin/dxvk em `third_party/dxvk-271`,
checkout do commit pinado, submodules `include/vulkan`,
`include/spirv`, `include/native/directx` (sem dxbc-spirv: na 2.7.1
o compilador DXBC ainda é o `src/dxbc` in-tree; sem libdisplay-info:
`wsi_edid.cpp` stubado como nos outros).

Novos: `gfx/dxvk/prepare_271.py`, `gfx/dxvk/CMakeLists_271.txt` +
`gfx/dxvk_271/CMakeLists.txt`, `gfx/dxvk/hp_wsi_271.cpp`,
`libhp_dxvk_271.so` em `android/native/CMakeLists.txt`,
`tools/build.sh` (prepare), `tools/build_android_so.sh` (target +
cópia fatal se faltar) e gate no CI
(`.github/workflows/build-lazy-apk.yml` exige o .so no APK).

Âncoras: o teste da avaliação anterior se confirmou aqui —
`prepare_269.py` contra a árvore v2.7.1 = **25/33**, as 8 falhas são
diferença fork-gplall × upstream (stubs win32-compat com
`Logger::warn`, contagem em `pickImageCount()` sem
`minSwapchainLatency`, sem shim `xmmintrin`, chunk em
`determineMaxChunkSize()`, header/ctor do `DxvkDevice` sem
`m_kmtLocal`/framepacer). O `prepare_271.py` é baseado no
`prepare_321.py` (que já tinha esses consertos) com os ajustes da
era 2.7: locks de `importBufferResource`/`importImageResource` da
2.6.9 (a 2.7.1 não trava; a 3.2.1 já travava), ctor vazio do device,
sem passo kfail470 (abaixo). Rodado em modo fatal contra a árvore
real pinada + submodules: **todas as âncoras casaram, 55 shaders
listados, sweep de pipeline-cache limpo** (glslangValidator local é
stub — só valida âncoras; CI compila os shaders de verdade).

Patches: hook de driver custom (PanVK/adrenotools), log →
runtime.log, semáforo/evento/CloseHandle do host, WSI HP registrada,
stub EDID, tracking de geração de surface, ignorar
`VK_SUBOPTIMAL_KHR`, cap `HP_SWAPCHAIN_MAX3`, cap de chunk 32 MiB,
locks de import, logger único, VkPipelineCache persistente em
**`dxvk271_cache/`** (nunca mistura com 269/321) com **todos** os 10
call-sites `vkCreate*Pipelines` ligados (contagens exatas iguais às
da v3.2.1 + sweep final fatal se sobrar `VK_NULL_HANDLE`).

`hp_wsi_271.cpp` = `hp_wsi_269.cpp` sem `saveWindowState`/
`restoreWindowState` (não existem na interface WsiDriver da 2.7.1) e
com o `bool` extra em `leaveFullscreenMode`.

## 2) Seleção, fallback, log (as armadilhas)

- Loader (`runtime/src/native_call.c`): ramo explícito `"2.7"`/
  `"271"` → `libhp_dxvk_271.so` **antes** do ramo genérico
  `ver[0]=='2'` → 2.6.9 (senão cairia na 2.6.9 em silêncio).
  Fallback pedido → 2.6.9 → 1.9.2 igual aos outros; como o fallback
  mascara falha de dlopen, o log prova pelo nome:
  `[dxvk-loader] requested backend '2.7.1' -> libhp_dxvk_271.so`,
  `[dxvk-loader] loaded DXVK backend: 2.7.1 from libhp_dxvk_271.so`
  e `[dxvk] effective backend=2.7.1 requested=2.7.1 ...` em
  `android_main.c` (identidade vem do backend carregado, parse
  `"2.7"` antes de `"2.6"`).
- Parse de pedido em `android_main.c` e `vk_driver.cpp`: `"2.7.1"`
  explícito **não** entra no downgrade de requisitos da 3.2.1
  (`RE2_VK_DXVK321_OK` só vale pra pedido 3.2.1/default).
- Launcher: botão DXVK cicla `1.9.2 → 2.6.9 → 1.10.3-async →
  3.2.1 → 2.7.1 (teste) → …`. Default/preset inalterados.
- Cache próprio `dxvk271_cache/` em prefetch, AutoBackup,
  tamanho/limpeza de cache do launcher. Nada é apagado na troca de
  backend. Upstream 2.7.1 não tem env de shader cache; só o
  `DXVK_STATE_CACHE_PATH` do patch de VkPipelineCache.
- Nome do backend: `2.7.1` (`gfx/hp_d3d11.cpp`, `HP_DXVK_VER_271`,
  com branch de cache própria antes do `#else` que cairia na raiz).

## 3) Chaves de conf: só as que existem na 2.7.1

Conferido no fonte v2.7.1 (`dxvk_options.cpp`, `d3d11_options.cpp`,
`dxgi_options.cpp`). Bloco comum (disableMsaa, maxFeatureLevel=11_0,
maxTessFactor=8, relaxedBarriers, maxFrameLatency) +
`d3d11.floatControls` (existe na 2.7.1; na 3.2.1 não) +
`dxgi.hideNvidiaGpu` no modo System (chave real upstream, igual
3.2.1). Bloco 2.7.1: `dxvk.enableGraphicsPipelineLibrary=False`
(GPL off, regra do dono), `dxvk.numCompilerThreads`,
`dxvk.enableDescriptorBuffer=False` (existe na 2.7.1, pinado off pro
1º teste como na 3.2.1), `d3d11.samplerLodBias=0.00` (travado,
override A/B igual), `d3d11.forceSampleRateShading=False`, VRAM
1800/768 Mali. Só Mali: `dxvk.tilerMode=True` (hipótese TBDR),
`d3d11.samplerAnisotropy=1` (override igual),
`d3d11.invariantPosition=False` (kill-switch `HP_DXVK_NO_INVPOS=0`,
mesma semântica da Mali 2.6.9).

**Não existem na 2.7.1 e NÃO são emitidas**: `dxvk.gplAsyncCache`,
`dxvk.enableAsync`, `dxvk.framePace`, `dxvk.minSwapchainLatency`,
`dxvk.useEarlyDiscard` (travado False na 2.6.9; sem controle
equivalente — se a folhagem branca voltar só na 2.7.1, é candidata),
`d3d11.zeroWorkgroupMemory`, `d3d11.ignoreGraphicsBarriers`,
`dxvk.enableDescriptorHeap`/`enablePresentTiming`/
`enableNvRawAccessChains`/`zeroShaderScratchMemory` (só 3.x).

## 4) Riscos honestos

- **Requisitos Vulkan**: 2.7.1 exige Vulkan 1.3
  (`DxvkVulkanApiVersion`) + features 1.2/1.3 + `VK_KHR_maintenance5`
  obrigatório (`VP_DXVK_requirements.json`); `load_store_op_none`/
  `maintenance6` são **opcionais** nela (na 3.2.1 são obrigatórios)
  — requisito mais leve que a 3.2.1, mas ainda pode não criar device
  no PanVK/Mali-G57. Nesse caso o log mostra o erro e/ou o fallback
  do loader pra 2.6.9 (nome no log denuncia).
- **kfail470 não portado**: o remap R11G11B10→RGBA16F da 3.2.1
  depende de `formatsAreBufferCopyCompatible`, que não existe na
  2.7.1; portar sem auditar os caminhos de cópia upload/readback
  dela seria chute com risco de corrupção. Com 2.7.1 + Mali +
  FristOneRR o `android_main` loga o aviso; a classe de panic do
  Kraid pode voltar (na sessão 6.0.4 foi não-fatal: Kraid off, jogo
  continuou). Primeiro teste sugerido: um por vez — 2.7.1 com o
  driver que ele já usa; se o panic aparecer no log, repetir com
  rc17 pra separar.
- Sem SDK/NDK/Java local: **sem compilação APK local**; CI é a prova
  de build e o celular do Eai é a prova de funcionamento.

## 5) Strings, versão

String nova `dxvk_271` + `caption_dxvk` atualizada nos **5 idiomas**
(pt-BR, mandarim, inglês, espanhol, alemão), paridade conferida.
Bump único: **1.0.3 / code 75**. Notice em `THIRD_PARTY_NOTICES.md`;
nota curta no `AGENTS.md`.

## 6) Testes locais (programador; CI é a prova de build)

- `prepare_271.py` contra a árvore real v2.7.1 pinada (submodules
  reais): âncoras todas casaram, 55 shaders, sweep limpo.
- Syntax-check host (`g++ -fsyntax-only`, defines/includes do CMake
  271) de **155 arquivos** (154 fontes do backend + `hp_wsi_271.cpp`
  + `hp_d3d11.cpp`): **todos limpos** (os 9 que incluem headers de
  shader gerados passaram com arrays stub locais; CI compila os
  shaders de verdade com glslangValidator). CMake configura via
  `add_subdirectory` (caminho real do `android/native`), 156 objetos.
- Testes host C existentes: **17/17 PASS** (test_sched, audio_prio,
  drs_shadow, hotpath, wave2/3/4/6/7/8/9/10/12/13, io_cache,
  lock_core, TestFpsMeter; io_cache precisa gnu11 pelo `typeof`,
  lock_core precisa `hp_wave9.c` além do comando do cabeçalho).
- `sh -n` nos 3 scripts alterados OK; strings XML válidas com
  paridade **428 chaves** nos 5 idiomas; `native_call.c` syntax OK;
  `python3 tools/audit_clean_tree.py`: **AUDIT PASS**.
- Não rodado local (sem NDK/Java): compilação Android completa e
  testes Java — CI/revisor cobrem.
