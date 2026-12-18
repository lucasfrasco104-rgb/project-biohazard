# Build 1.0.8 / code 80 — panDXVK "1.10 Mali" (opção de teste)

Base: `exp/integra-fila-0516` @ `62a6029` (1.0.7/code 79, DXVK 1.5.5
local aprovada na revisão, não subiu — por isso o bump novo,
version/code nunca reusados). **Local, sem push, nada no repo
público, sem release.** Upload só com ordem explícita do Eai, depois
da revisão independente.

Backend novo **opcional**: **panDXVK v1.10.3-panVK.5** (isygold,
GitHub público, licença **zlib/libpng**), tag
`v1.10.3-panVK.5` → commit pinado
`3b5becc02e39d4c0883be2a12c982dec39237c93` (conferido com
`git ls-remote`; tag leve, ref == commit), compilado **da fonte
pinada** (`tools/fetch_deps.sh` clona `isygold/panDXVK` em
`third_party/dxvk-pan` e faz checkout do commit; **nenhum binário/
DLL de release é baixado**). Padrão continua **3.2.1 + FristOneRR**
(definitivo 6.0.4), fallback automático continua **pedido → 2.6.9 →
1.9.2**, nenhum backend/driver removido (1.9.2, 1.10.3-async, 2.6.9,
3.2.1, 2.7.1, 3.1.1, 1.7.3, 1.7.2 e 1.5.5 intactos), preset Mali
intocado. Funcional só após CI verde + teste no celular.

## Benefício duvidoso (documentado, sem promessa)

O panDXVK é baseado no DXVK v1.10.3 (via dxvk-sarek) e adiciona um
transcode **BC1–BC7 → ASTC 4x4 na CPU** (decode BC → RGBA8 → encode
ASTC) para PanVK/Mali sem `textureCompressionBC`. O gate dele
(`DxvkAdapter::isPanVkTranscode`) só ativa com vendor `0x13B5` +
`textureCompressionASTC_LDR` + (**sem** `textureCompressionBC` ou
`PANDXVK_FORCE_TRANSCODE=1`). No stack provado do Eai (3.2.1 +
FristOneRR) o jogo já renderiza — se o driver reporta BC, o
transcode **nem ativa** e sobra um DXVK 1.10.3 velho; se forçar com
`PANDXVK_FORCE_TRANSCODE=1`, cada textura paga decode+encode na CPU
(o README upstream fala em 10–30 ms por subresource em textura
grande), justamente no gargalo já medido (CPU/tradução). ASTC 4x4
também é lossy e BC6H vira ASTC LDR clampado. **Não** setamos
`PANDXVK_FORCE_TRANSCODE` por padrão. Valor é diagnóstico/comunidade
(ordem do Eai: colocar todas as versões mesmo demorando). Gap
conhecido upstream: caminho `AppendSlice` sem patch.

Valores travados: VRAM **1800** (`dxgi.maxDeviceMemory` existe no
panDXVK), `samplerLodBias=0.00` e `useEarlyDiscard=False` **não
expressáveis** neste backend (chaves inexistentes no panDXVK, sem
controle equivalente — risco de folhagem branca só nesta opção de
teste, igual aos legados), 5 flags OFF (`W64_JIT_DEEP`,
`W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`, `HP_DIRCACHE`, `HP_IO_CACHE`),
cache `re2jit-v8` intocado, ResizeBuffers/resolução/swapchain/
`re7.exe` intocados.

## 1) Fonte, graft, prepare, empacotamento

- `gfx/dxvk/prepare_pan.py`: mesmo graft/patch set do
  `prepare_1103.py` (camada nativa do dxvk-native pinado
  `c8dc91fa…`, async do projeto via `DXVK_ASYNC`, pipeline cache
  persistente, TBDR, switches Mali/Adreno), âncoras revalidadas
  contra a árvore pinada do panDXVK. **Fatal**: âncora/graft
  faltando → exit não-zero **sem** `PREPARE_PAN_SHA256` (CMake
  recusa a árvore). Gate de identidade extra: os arquivos do
  transcode (`util_bc_to_astc.h`, `util_astc_encode.h`,
  `util_bc_decode.h`, `isPanVkTranscode`,
  `PANDXVK_FORCE_TRANSCODE`) têm que existir na árvore preparada.
  O código BC→ASTC do panDXVK em si não é alterado.
  `DXVK_VERSION "1.10.3-panVK.5-re2-android"`.
- `gfx/dxvk/hp_wsi_pan.cpp`: cópia do `hp_wsi_1103.cpp` com geração
  HWND nova **`0x7000`** (192=0x1000, 269/271/311/321=0x2000,
  1103=0x3000, 173=0x4000, 172=0x5000, 155=0x6000 — sem colisão).
- `gfx/dxvk/CMakeLists_pan.txt` + `gfx/dxvk_pan/CMakeLists.txt`:
  target `hp_dxvk_pan` → **`libhp_dxvk_pan.so`**, define
  `HP_DXVK_VER_PAN=1`, gate forte de SHA do `prepare_pan.py` igual
  aos outros backends. `android/native/CMakeLists.txt`:
  `DXVK_PAN_SOURCE=build/dxvk-pan`, `add_subdirectory` só se
  `PREPARE_PAN_SHA256` existir.
- `tools/build.sh`: passo 3/7 prepara `build/dxvk-pan`
  (`prepare_pan.py` + `shaders.py`), fatal se âncora falhar.
  `tools/build_android_so.sh`: target `hp_dxvk_pan` na lista do
  ninja e **cópia fatal** de `libhp_dxvk_pan.so` (faltando → exit 1,
  nunca APK sem o backend em silêncio). CI
  (`.github/workflows/build-lazy-apk.yml`): gate de conteúdo do APK
  inclui `libhp_dxvk_pan.so` na lista obrigatória.
- Launcher: ciclo `… → 1.5.5 (teste) → 1.10 Mali (teste) → 1.9.2 …`,
  pref `"1.10 Mali"`, string `dxvk_pan` nos 5 idiomas +
  `caption_dxvk` citando a 1.10 Mali como opção extra de teste.
  Default/preset inalterados; tamanho e limpeza de cache incluem
  `dxvkpan_cache` (Launcher + AutoBackup + prefetch).

## 2) Loader, identidade, cache, conf

- Loader (`runtime/src/native_call.c`): ramo explícito
  **`"pan"`/`"Pan"`/`"Mali"` → `libhp_dxvk_pan.so` antes dos
  genéricos** (logo antes do ramo `1.10`/`1103`/`async1103`, senão
  `"1.10 Mali"` carregaria a 1.10.3-async em silêncio;
  `"1.10.3-async"` não contém `pan`/`Pan`/`Mali`, sem colisão).
  Fallback pedido → 2.6.9 → 1.9.2 já genérico; o log
  `[dxvk-loader] requested/loaded` nomeia o backend que rodou,
  fallback nunca se mascara de 1.10 Mali.
- Identidade pelo nome **carregado** (`"1.10 Mali"`, match `Mali`
  antes do genérico `"1.10"`/default 1.9.2), enum
  `DXVK_BACKEND_PAN=9`, `is_dxvk_pan`; cache próprio
  **`dxvkpan_cache`** + `DXVK_STATE_CACHE_PATH` (sem
  `DXVK_SHADER_CACHE_PATH`, que não existe no panDXVK); log
  `[dxvk] effective backend=1.10 Mali …`. `gfx/hp_d3d11.cpp`:
  mesmo cache no create-device e nome carregado `"1.10 Mali"`.
- `vk_driver.cpp` e parse do pedido no `android_main.c`: 1.10 Mali
  é backend Vulkan 1.1, **opt-out** do probe/downgrade de requisitos
  3.x (lista known-other, match `pan`/`Pan`/`Mali` antes do
  genérico `1.10`).
- Conf: só chaves **verificadas existentes** na fonte pinada
  (`dxvk_options.cpp`/`d3d11_options.cpp`/`dxgi_options.cpp` +
  `d3d11.maxFeatureLevel` lido em `d3d11_device.cpp`). Bloco comum:
  `disableMsaa`, `maxFeatureLevel=11_0`, `maxTessFactor`,
  `relaxedBarriers`, `dxgi.maxFrameLatency`, `floatControls`,
  `ignoreGraphicsBarriers` (todos existem no panDXVK). Bloco
  próprio: `dxvk.numCompilerThreads`,
  `d3d11.zeroInitWorkgroupMemory=False` (grafia do panDXVK),
  Mali: `samplerAnisotropy=1` (override
  `HP_DXVK_SAMPLER_ANISO`), `invariantPosition=False`
  (kill-switch `HP_DXVK_NO_INVPOS=0`), VRAM
  `dxgi.maxDeviceMemory=1800` + shared 768/1024. System mode:
  sem `hideNvidiaGpu` em nenhuma grafia → `dxgi.nvapiHack=True`;
  tearFree é **`dxgi.tearFree=False`** (chave real no panDXVK).
  **Não emitidas** (inexistentes no panDXVK): `dxvk.enableAsync`
  (async é por env `DXVK_ASYNC`, igual à 1.10.3-async),
  `dxvk.useEarlyDiscard`, `dxvk.shrinkBindingSlots`,
  `d3d11.maxQueuedFrames`, `d3d11.allowMapFlagNoWait`,
  `d3d11.samplerLodBias`, `dxvk/dxgi.hideNvidiaGpu`, GPL/framePace/
  minSwapchainLatency.

## 3) kfail470

Remap R11G11B10→RGBA16F **não portado**: o panDXVK é base 1.10.3 e
não tem o caminho `formatsAreBufferCopyCompatible` da 3.2.1 (mesmo
bloqueio da 2.7.1/legados; `dxgi_format.cpp` mantém
`VK_FORMAT_B10G11R11_UFLOAT_PACK32`). Com Mali+FristOneRR o log avisa
`R11G11B10 remap NOT applied … kfail470 Kraid panic class possible`
— na sessão 6.0.4 esse panic foi não-fatal (Kraid off, jogo
continuou), mas aqui é risco aberto deste backend de teste.

## 4) Riscos abertos

- Sem `useEarlyDiscard`/`samplerLodBias`: folhagem branca pode
  voltar **só** neste backend (valores travados intactos nos
  outros; nada mudou no padrão).
- Transcode BC→ASTC pode nem ativar (driver com BC) ou custar CPU
  se forçado; `AppendSlice` sem patch upstream.
- Backend 1.10.3 velho: sem os fixes da 3.2.1; esperado pior.
- Não testado no celular; CI é a prova de build.

## 5) Licença / terceiros

`THIRD_PARTY_NOTICES.md`: entrada panDXVK v1.10.3-panVK.5
(isygold, zlib/libpng, commit pinado, fonte compilada, sem binário).
`AGENTS.md`: linha do backend na seção DXVK.

## 6) Testes locais (programador; CI é a prova de build)

- Pin conferido com `git ls-remote` (tag `v1.10.3-panVK.5` →
  `3b5becc0…`); licença zlib/libpng lida no `LICENSE` da tag.
- `prepare_pan.py` contra a árvore real pinada + dxvk-native
  pinado, modo fatal: **todas as âncoras casaram** de primeira
  (avaliação prévia confirmada), `PREPARE_PAN_SHA256` +
  `PINNED_REVISION` gerados, `version.h` correto. Pin errado
  (árvore do dxvk-native como fonte): **exit 1** sem gerar gate.
  `shaders.py`: sem `glslangValidator` local — CI compila os
  shaders de verdade (igual à 1.10.3); stubs locais só pro
  syntax-check abaixo.
- Syntax-check host (g++ `-fsyntax-only`, defines/includes do
  CMake pan) dos **144 arquivos** do target (fontes do backend +
  `hp_wsi_pan.cpp` + `hp_d3d11.cpp`, headers de shader stub
  locais): **140/144 limpos**. As 4 falhas são o mesmo artefato
  host conhecido (`std::ifstream/ofstream(const wchar_t*)` em
  `config.cpp`/`log.cpp`/`dxvk_state_cache.cpp`/`d3d11_shader.cpp`
  — código idêntico ao dxvk-native 1.9.2 que compila no CI com
  NDK clang/libc++; libstdc++ host não tem esse overload).
  CMake configura via `add_subdirectory` (caminho real do
  `gfx/dxvk_pan`), 144 objetos no target `hp_dxvk_pan`.
- Ordem do loader/identidade conferida por script (`pan`/`Mali`
  antes de `1.10`; `"1.10.3-async"` não casa o ramo pan), geração
  WSI `0x7000` única, paridade de strings **433 chaves** nos 5
  idiomas, XML válido, `native_call.c` syntax OK, `sh -n` nos
  scripts, `python3 tools/audit_clean_tree.py` PASS.
- Sem SDK local: **nenhum APK** gerado aqui; build de verdade é o
  CI quando o Eai mandar subir.
