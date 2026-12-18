# Build 6.0.2 / code 69 — DXVK 3.2.1 (opção) + PanVK FristOneRR v4.0.1 (opção)

Base: `exp/integra-fila-0516` @ `f0a2f84` (6.0.1/code 68, verde).
Ordem do Eai: colocar DXVK 3.2.1 com as otimizações da 2.6.9
adaptadas, e o driver PanVK FristOneRR v4.0.1 que ele enviou —
**os dois como opções separadas selecionáveis no launcher**.
Padrão e preset Mali continuam DXVK 2.6.9 + PanVK faux123 rc17;
cadeia de driver imported → embedded rc17 → System intacta;
escolhas explícitas vencem. Sem promessa de FPS nem de que carregue:
o teste no celular decide. **Sem push nesta etapa** (revisão
independente depois; upload só com ordem do Eai).

Valores travados intactos: `samplerLodBias=0.00`,
`useEarlyDiscard=False` (2.6.9; na 3.2.1 a chave não existe — ver
abaixo), VRAM 1800, GPL off, `HP_IO_CACHE` OFF por padrão, JIT
deep/direct-link fora, caches não apagados, ResizeBuffers/
resolução/SurfaceView/`re7.exe` intocados.

## 1) DXVK 3.2.1 — fonte oficial e empacotamento

- Release oficial existe: `doitsujin/dxvk` **v3.2.1**, publicada
  2026-12-08. Asset `dxvk-3.2.1.tar.gz` baixado e conferido:
  sha256 `18798917339c189a6b310f7f72a52fb85bbffc3b2c947b7934b5d271e522405c`,
  idêntico ao digest da API do GitHub. **Mas o asset é só DLL
  Windows (x32/x64)** — inutilizável neste port nativo.
- Padrão do repo (igual 1.10.3): compilar do fonte pinado.
  `tools/fetch_deps.sh` clona `doitsujin/dxvk` em
  `third_party/dxvk-321` e faz checkout do commit exato da tag
  `83247ae03db742faee609d31619a86dcdbfe0a3e` (tag anotada
  `d04838865fd525ab3509f57174e569422655496b`), com submodules
  `include/vulkan`, `include/spirv`, `include/native/directx`,
  `subprojects/dxbc-spirv` (+ SPIRV-Headers dele).
- Novo backend no mesmo padrão dos outros três:
  `gfx/dxvk/prepare_321.py` (patches ancorados na árvore v3.2.1,
  falha alto se âncora mudar), `gfx/dxvk/CMakeLists_321.txt` +
  `gfx/dxvk_321/CMakeLists.txt`, `gfx/dxvk/hp_wsi_321.cpp`
  (interface WSI idêntica à 2.6.9), `libhp_dxvk_321.so` no
  `android/native/CMakeLists.txt`, `tools/build.sh` (prepare),
  `tools/build_android_so.sh` (target + cópia fatal se faltar) e
  gate no CI (`.github/workflows/build-lazy-apk.yml` exige o .so).
- Loader (`runtime/src/native_call.c`): `3.2.1` → `libhp_dxvk_321.so`,
  fallback pedido → 2.6.9 → 1.9.2 (se a 3.2.1 não carregar, cai pra
  2.6.9 e o log mostra). Nome do backend: `3.2.1`
  (`gfx/hp_d3d11.cpp`, `HP_DXVK_VER_321`).
- Launcher: botão DXVK cicla `1.9.2 → 2.6.9 → 1.10.3-async →
  3.2.1 (Teste experimental) → …`. Default continua o que já era
  (pref ausente = 1.9.2; preset Mali = 2.6.9, `MaliPreset` intocado).
- Log de boot da versão efetiva (pós-fallback):
  `[dxvk] effective backend=<nome> requested=<pref>` em
  `android_main.c`, além do `[dxvk-loader] loaded DXVK backend: …`
  que já existia.
- Cache separado: **`dxvk321_cache/`** (nunca mistura com
  `dxvk269_cache`): `DXVK_STATE_CACHE_PATH` (VkPipelineCache do
  patch, `vk_pipeline.cache`) + `DXVK_SHADER_CACHE_PATH` (env do
  shader cache upstream 3.2.1). Incluído em prefetch, AutoBackup,
  tamanho/limpeza de cache do launcher. Nada é apagado na troca
  de backend.

### Patches do prepare_321.py (adaptados do prepare_269.py)

Hook de driver custom (PanVK/adrenotools), log → runtime.log,
semáforo/evento/CloseHandle do host, WSI HP registrada, stub EDID,
tracking de geração de surface, ignorar `VK_SUBOPTIMAL_KHR`,
cap de swapchain `HP_SWAPCHAIN_MAX3` (mesmo gate autorizado,
present mode intocado), cap de chunk de memória 32 MiB, logger
único, VkPipelineCache persistente em `dxvk321_cache` com **todos**
os 10 call-sites `vkCreate*Pipelines` ligados (contagens exatas +
sweep final que falha se sobrar `VK_NULL_HANDLE`). Diferenças
upstream já resolvidas e **não** repatchadas: import de recurso já
vem com lock, sem shim xmmintrin, compilador DXBC é o subproject
`dxbc-spirv` (SM3+SM5+SPIRV), sem framepacer.

### Chaves: adaptadas vs ausentes na 3.2.1

Conferido no fonte v3.2.1 (`dxvk_options.cpp`,
`d3d11_options.cpp`, `dxgi_options.cpp`, `dxvk.conf`). Só chave
existente é emitida; chave morta não entra.

Adaptadas do conjunto validado Mali 2.6.9 (bloco comum + bloco
3.2.1 em `android_main.c`):

| Chave | Valor | Nota |
|---|---|---|
| `d3d11.disableMsaa` | True | bloco comum |
| `d3d11.maxFeatureLevel` | 11_0 | bloco comum |
| `d3d11.maxTessFactor` | 8 | bloco comum |
| `d3d11.relaxedBarriers` | True (kill-switch existente) | bloco comum |
| `dxgi.maxFrameLatency` | FrameQ | bloco comum |
| `dxvk.enableGraphicsPipelineLibrary` | **False** | GPL off (regra do dono) |
| `dxvk.numCompilerThreads` | 2 (env existente) | |
| `d3d11.samplerLodBias` | **0.00** | valor travado; override A/B `HP_DXVK_SAMPLER_LOD_BIAS` igual 2.6.9 |
| `d3d11.forceSampleRateShading` | False | pin do default |
| `d3d11.samplerAnisotropy` | 1 (só Mali) | igual 2.6.9, env A/B igual |
| `dxgi.maxDeviceMemory` / `maxSharedMemory` | **1800** / 768 Mali | igual 2.6.9 |
| `dxvk.tilerMode` | True (só Mali) | **hipótese** TBDR; upstream Auto só detecta Turnip |
| `dxvk.enableDescriptorHeap` / `enableDescriptorBuffer` | False | caminho novo 3.x pinado off p/ 1º teste |
| `dxvk.enablePresentTiming` | False | idem |
| `dxvk.enableNvRawAccessChains` | False (só Mali) | extensão NVIDIA |
| `dxvk.zeroShaderScratchMemory` | False | pin do default (não é o zeroWorkgroupMemory) |

**Não existem na 3.2.1 upstream (são do fork gplall) e NÃO são
emitidas** — sem equivalente direto:

- `dxvk.gplAsyncCache` (GPL off é só o enableGraphicsPipelineLibrary=False)
- `dxvk.enableAsync` (compilação async é o modelo de workers upstream, sem toggle)
- `dxvk.framePace` / `dxvk.minSwapchainLatency` (sem framepacer; latência fica FrameQ + cap MAX3)
- `dxvk.useEarlyDiscard` (**travado False na 2.6.9; na 3.2.1 não há esse controle** — se a folhagem branca voltar só na 3.2.1, é candidata)
- `d3d11.floatControls` (decidido por feature do device upstream)
- `d3d11.invariantPosition`, `d3d11.zeroWorkgroupMemory`,
  `d3d11.ignoreGraphicsBarriers`

### Risco conhecido (honesto)

DXVK 3.2.1 exige **Vulkan 1.3** (`DxvkVulkanApiVersion`) + features
1.2/1.3 (timelineSemaphore, bufferDeviceAddress, dynamicRendering,
synchronization2, subgroupSizeControl, …) + extensões obrigatórias
`VK_KHR_load_store_op_none`, `VK_KHR_maintenance5`,
`VK_KHR_maintenance6`, `VK_EXT_depth_clip_enable`,
`VK_EXT_robustness2` e 256 B de push constants (ou descriptor
heap) — `VP_DXVK_requirements.json` / `dxvk_device_info.cpp` do
v3.2.1. No PanVK/Mali-G57 pode nem criar device; nesse caso o log
mostra `Device does not support required feature …` e/ou fallback
do loader. É por isso que é opção separada, sem promessa. O Eai
testou 3.2.1 no emulador (FPS menor, jogável) — emulador não prova
PanVK. Primeiro teste sugerido: DXVK 3.2.1 + driver Auto (rc17);
depois, separado, FristOneRR (um por vez, senão não dá pra saber
quem quebrou).

## 2) PanVK FristOneRR v4.0.1 — opção de driver

Arquivo do Eai: `PanVK-FristOneRR-v4.0.1_0_8jah.zip`,
**8.652.867 bytes**, sha256
`d047e424f2a12662e35e74d8c6c680756b6dafe163107ab9485e303be743f4a5`.
Conteúdo: `libvulkan_panfrost.so` (30.216.920 B, ELF64 AArch64,
sha256 `a2ac19c6e57bcafb2b7b4c879ccf5cadebc9249249515d2c5fd111823423caf0`),
`meta.json` (name/driverVersion "FristOneRR v4.0.1 (Mesa 27.0.0)",
author FristOneRR, vendor Mesa, packageVersion 1, minApi 28,
libraryName libvulkan_panfrost.so) e `LICENSE-Mesa.txt` (MIT,
Mesa + FristOneRR, fonte github.com/FristOneRR-Admin/FristOneRR-Panvk-Source).

Empacotamento no padrão existente do rc17 embedded: assets base64
em partes <2 MiB (`panvk_frist401.adpkg.zip.b64.part01..07`,
roundtrip conferido = zip original), extração verificada por
sha256/tamanho/ELF ARM64 em `VulkanDriverManager` (generalizado
pra `BundledSpec`; rc17 com os mesmos valores/caminho de sempre),
licença extraída junto da lib, gate no CI (partes + tamanho
decodificado exato 8.652.867). Audit clean-room passa (sem .so
tracked, nenhuma parte >2 MiB). Notice em `THIRD_PARTY_NOTICES.md`.

Como aparece: botão Driver cicla `Auto → Turnip → System →
PanVK FristOneRR v4.0.1 (Mesa 27.0.0, teste) → custom…`. Só extrai
quando selecionado (pre-warm no launcher só nesse modo). Seleção
explícita resolve pro caminho custom nativo em `Re7Activity`, com
log `[driver] effective driver selection: PanVK FristOneRR v4.0.1
…` + summary nativo do driver efetivo; falha de extração cai pra
Auto. **Auto/default/preset continuam faux123 rc17** e a cadeia
imported → rc17 → System não muda.

Histórico honesto: FristOneRR anterior **não funcionava** no
celular do Eai (wrapper abandonado, builds não carregavam). Esta
v4.0.1 (Mesa 27.0.0) entra só pra teste dele, sem promessa — se
não abrir, voltar pra Auto resolve sem reinstalar.

## 3) Strings, versão

Strings novas `dxvk_321` e `drv_frist401` + captions
`caption_dxvk`/`caption_driver` atualizadas nos **5 idiomas**
(pt-BR, mandarim, inglês, espanhol, alemão), paridade conferida
(416 chaves em cada, sem falta/sobra) e XML válido.
Bump único: **6.0.2 / code 69**.

## 4) Testes locais (programador; CI é a prova de build)

- `prepare_321.py` rodado contra a árvore real v3.2.1 pinada
  (submodules reais): âncoras todas casaram, 22 shaders listados,
  sweep de pipeline-cache limpo. (Local sem glslangValidator: stub
  só pra validar âncoras; CI compila os shaders de verdade.)
- Syntax-check host (`g++ -fsyntax-only`, defines/includes do
  CMake 321) dos arquivos patchados + `hp_wsi_321.cpp` +
  `hp_d3d11.cpp`: limpo (único erro foi header de shader stubado
  localmente). A varredura de todos os ~230 fontes do backend foi
  iniciada mas não concluiu neste ambiente (quota de CPU); não é
  prova de link — CI é a prova de build.
- `tools/test_sched.c` (host, inclui swapchain-max3): OK.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS**.
- `sh -n` nos scripts alterados; XML das 5 strings parseado;
  roundtrip base64 do FristOneRR = zip original (sha confere).
- Não rodado local (sem NDK/Java neste ambiente): compilação
  Android completa e testes Java — CI/revisor cobrem; build verde
  ainda **não** é fato até o Actions rodar após push autorizado.
