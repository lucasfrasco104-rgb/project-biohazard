# Build 1.0.10 / code 82 — DXVK 3.1.0 oficial (opção de teste)

Base: `dd9a3de` (1.0.9/code 81, DXVK 3.2.0 local aprovado, não
subiu — por isso o bump novo, version/code nunca reusados).
**Local, sem push, nada no repo público, sem release.** Upload só
com ordem explícita do Eai, depois da revisão independente.

Backend novo **opcional**: DXVK **3.1.0 upstream oficial**
(doitsujin/dxvk, tag `v3.1`, commit pinado
`70d7508c01201ed3d4bfb33da42ba834eafe3857`, tag anotada
`a1596f766f236244686c0c0fffba4416f0e185b1`, conferido com
`git ls-remote`). Padrão continua **3.2.1 + FristOneRR** (definitivo
6.0.4), fallback automático continua **2.6.9 → 1.9.2**, nenhum
backend/driver removido, preset Mali intocado. Sem promessa de FPS:
ganho esperado zero no celular do Eai (é a versão imediatamente
anterior à 3.1.1); valor é diagnóstico/comunidade (ordem dele:
colocar todas as versões mesmo demorando; só a 2.4.1 fica fora, por
regressão provada). Funcional só após CI verde + teste no celular.

Valores travados intactos: `samplerLodBias=0.00` (emitido também na
3.1.0), `useEarlyDiscard=False` (2.6.9; chave inexistente na 3.1.0
upstream — não emitida), VRAM 1800, GPL off, 5 flags OFF
(`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8` intocado,
ResizeBuffers/resolução/swapchain/`re7.exe` intocados (só o gate já
autorizado `HP_SWAPCHAIN_MAX3`, mesmo da 2.6.9/3.2.1/3.1.1/3.2.0).

## 1) Fonte, prepare, empacotamento

Mesmo padrão dos outros backends (compilar da fonte pinada, nunca
binário): `tools/fetch_deps.sh` clona doitsujin/dxvk em
`third_party/dxvk-310`, checkout do commit pinado, submodules
`include/vulkan`, `include/spirv`, `include/native/directx`,
`subprojects/dxbc-spirv` (+ `spirv_headers` dele) — mesmo conjunto
da 3.1.1; sem libdisplay-info (`wsi_edid.cpp` stubado como nos
outros).

Novos: `gfx/dxvk/prepare_310.py`, `gfx/dxvk/CMakeLists_310.txt` +
`gfx/dxvk_310/CMakeLists.txt`, `gfx/dxvk/hp_wsi_310.cpp` (geração de
surface própria **0x9000**, sem colidir com 0x1000–0x8000 dos outros
backends), `libhp_dxvk_310.so` em `android/native/CMakeLists.txt`,
`tools/build.sh` (prepare), `tools/build_android_so.sh` (target +
cópia fatal se faltar) e gate no CI
(`.github/workflows/build-lazy-apk.yml` exige o .so no APK).

`prepare_310.py` é cópia quase literal do `prepare_311.py` (diff
módulo renomeação 311→310/3.1.1→3.1.0 = só o cabeçalho; idem
`CMakeLists_310.txt` e `hp_wsi_310.cpp` módulo geração 0x9000 — a
interface WsiDriver da 3.1.0 é a mesma da 3.1.1, com
`saveWindowState`/`restoreWindowState`). Rodado em modo fatal
contra a árvore real pinada + submodules, **todas as âncoras
casaram, 22 shaders listados, sweep de pipeline-cache limpo**
(glslangValidator local é stub — só valida âncoras; CI compila os
shaders de verdade).

Patches herdados da 3.1.1: hook de driver custom (PanVK/adrenotools),
log → runtime.log, semáforo/evento/CloseHandle do host, WSI HP
registrada, stub EDID, tracking de geração de surface, ignorar
`VK_SUBOPTIMAL_KHR`, cap `HP_SWAPCHAIN_MAX3`, cap de chunk 32 MiB,
logger único, VkPipelineCache persistente em **`dxvk310_cache/`**
(nunca mistura com 269/271/311/320/321) com todos os call-sites
`vkCreate*Pipelines` ligados (contagens exatas da 3.1.1 + sweep final
fatal se sobrar `VK_NULL_HANDLE`).

**kfail470 portado**: a 3.1.0 tem `formatsAreBufferCopyCompatible`
(`src/dxvk/dxvk_context.cpp`, mesmos call-sites da 3.1.1), então o
remap R11G11B10→RGBA16F do passo 14 do `prepare_311.py` foi portado
igual, com o mesmo gate do host (Mali + FristOneRR efetivo +
backend 3.2.1/3.1.1/3.2.0/3.1.0, kill-switch
`HP_R11G11B10_RGBA16F=0`).

## 2) Seleção, fallback, log (a armadilha principal: 3.1.0 × 3.1.1)

`"3.1.0"` contém `"3.1"`, então **todo** match é exato e vem antes
do genérico da 3.1.1:

- Loader (`runtime/src/native_call.c`): ramo explícito `"3.1.0"`/
  `"310"` → `libhp_dxvk_310.so` **antes** de `"3.1"`/`"311"` (senão
  cairia na 3.1.1 em silêncio). Fallback pedido → 2.6.9 → 1.9.2
  igual aos outros; o log prova pelo nome: `[dxvk-loader] requested
  backend '3.1.0' -> libhp_dxvk_310.so`, `[dxvk-loader] loaded DXVK
  backend: 3.1.0 from libhp_dxvk_310.so` e `[dxvk] effective
  backend=3.1.0 requested=3.1.0 ...` em `android_main.c`
  (identidade vem do backend carregado, parse exato `"3.1.0"` antes
  de `"3.1"`).
- Pedido: `dxvk_req_is_310` exato antes da lógica genérica;
  `dxvk_req_is_311` exclui 3.1.0 explicitamente e
  `dxvk_req_is_321` também (o `"310"` puro não casa nenhum opt-out
  dela), então o downgrade de requisitos loga `3.1.0`/
  `fallback=dxvk310-requirements`, nunca mascarado como 3.1.1. Em
  `vk_driver.cpp` o probe já cobria a 3.1.0 (`"3.1.0"` contém
  `"3.1"`; `"310"` puro não casa nenhum opt-out) — só o comentário
  foi atualizado pra dizer isso.
- **Requisitos Vulkan/driver**: a 3.1.0 exige o mesmo conjunto da
  3.2.1/3.1.1 (conferido em `dxvk_device_info.cpp`/
  `dxvk_instance.h` da v3.1: Vulkan 1.3, `VK_KHR_maintenance5`/
  `maintenance6`, `VK_KHR_load_store_op_none`,
  `VK_EXT_depth_clip_enable`, `VK_EXT_robustness2` obrigatórios).
  Mesmo tratamento: probe rejeita candidato sem os requisitos
  enquanto houver fallback; se o driver efetivo ainda não tiver
  (`RE2_VK_DXVK321_OK=0`), downgrade pra 2.6.9 com log nomeando a
  3.1.0 — falha não vira crash de device creation dentro do jogo.
- Launcher: botão DXVK cicla `… → 1.10 Mali (teste) → 3.2.0 (teste)
  → 3.1.0 (teste) → 1.9.2`. Default/preset inalterados.
- Cache próprio `dxvk310_cache/` (pipeline + shader cache,
  `DXVK_SHADER_CACHE_PATH` existe na 3.1.0) em prefetch, AutoBackup,
  tamanho/limpeza de cache do launcher. Nada é apagado na troca de
  backend.
- Nome do backend: `3.1.0` (`gfx/hp_d3d11.cpp`, `HP_DXVK_VER_310`,
  branch de cache e de nome próprias).

## 3) Chaves de conf: só as que existem na 3.1.0

Conferido no fonte v3.1 (`dxvk_options.cpp`, `d3d11_options.cpp`,
`dxgi_options.cpp`, `d3d11_device.cpp`): **todas** as chaves do
bloco 3.1.1 existem na 3.1.0, então o bloco é o mesmo conjunto
validado, renomeado. Bloco comum (disableMsaa, maxFeatureLevel=11_0,
maxTessFactor=8, relaxedBarriers, maxFrameLatency) +
`dxgi.hideNvidiaGpu` no modo System (chave real upstream) +
`dxvk.tearFree` (existe na 3.1.0). Bloco 3.1.0:
`dxvk.enableGraphicsPipelineLibrary=False` (GPL off, regra do dono),
`dxvk.numCompilerThreads`, `dxvk.enableDescriptorHeap=False`,
`dxvk.enableDescriptorBuffer=False` (existem na 3.1.0, pinados off
como na 3.1.1), `d3d11.samplerLodBias=0.00` (travado, override A/B
igual), `d3d11.forceSampleRateShading=False`, VRAM 1800/768 Mali.
Só Mali: `dxvk.tilerMode=True` (hipótese TBDR),
`dxvk.enableNvRawAccessChains=False` (extensão NVIDIA),
`d3d11.samplerAnisotropy=1` (override igual).

**Não existem na 3.1.0 e NÃO são emitidas**:
`dxvk.enablePresentTiming` e `dxvk.zeroShaderScratchMemory` (só
3.2.x — mesma diferença da 3.1.1), `dxvk.gplAsyncCache`,
`dxvk.enableAsync`, `dxvk.framePace`, `dxvk.minSwapchainLatency`,
`dxvk.useEarlyDiscard` (travado False na 2.6.9; sem controle
equivalente — se a folhagem branca voltar só na 3.1.0, é candidata),
`d3d11.floatControls`, `d3d11.invariantPosition`,
`d3d11.zeroWorkgroupMemory`, `d3d11.ignoreGraphicsBarriers`
(exclusões do bloco comum atualizadas pra incluir a 3.1.0).

## 4) Riscos honestos

- **Requisitos Vulkan**: mesmo conjunto pesado da 3.2.1/3.1.1. No
  Mali-G57 ela só cria device onde a 3.2.1 já cria (FristOneRR
  v4.0.1 provado); com rc17/System sem o conjunto, o downgrade
  logado pra 2.6.9 acontece antes do jogo — o log denuncia pelo
  nome, não é falha silenciosa.
- **kfail470**: remap portado, mas o panic nunca foi provado
  corrigido nem na 3.2.1 (na sessão 6.0.4 ele voltou e foi
  não-fatal: Kraid off, jogo continuou). Na 3.1.0 o comportamento
  esperado é o mesmo da 3.1.1; só o teste no celular diz.
- Sem SDK/NDK/Java local: **sem compilação APK local**; CI é a prova
  de build e o celular do Eai é a prova de funcionamento.

## 5) Strings, versão

String nova `dxvk_310` + `caption_dxvk` atualizada nos **5 idiomas**
(pt-BR, mandarim, inglês, espanhol, alemão), paridade conferida
(435 chaves). Bump único: **1.0.10 / code 82**. Notice em
`THIRD_PARTY_NOTICES.md`; nota curta no `AGENTS.md`.

## 6) Testes locais (programador; CI é a prova de build)

- `prepare_310.py` contra a árvore real v3.1 pinada (submodules
  reais): âncoras todas casaram, 22 shaders, sweep limpo,
  `dxvk310_cache` e patch kfail470 presentes na árvore preparada.
- Syntax-check host (`g++ -fsyntax-only`, defines/includes do CMake
  310) de **199 arquivos** (fontes do backend incl. dxbc-spirv +
  `hp_wsi_310.cpp` + `hp_d3d11.cpp`): **199/199 limpos** (headers de
  shader gerados são stub local; CI compila os shaders de verdade
  com glslangValidator).
- Parse do loader provado com harness compilado do código real
  extraído de `native_call.c`: `3.1.0`/`310` → `libhp_dxvk_310.so`,
  `3.1.1`/`311`/`3.1` → 311, `3.2.0`/`320` → 320, `3.2.1`/`321` →
  321, vazio/NULL → 321 (padrão), demais inalterados.
- Testes host C existentes: **16 PASS** (sched, audio_prio,
  drs_shadow, hotpath, wave2/3/4/6/8/9/10/12/13, lock_core,
  io_cache, TestFpsMeter). Notas honestas: `test_wave4` precisou
  rodar sem `-Werror` (warning pré-existente em arquivo intocado
  por esta mudança; as duas rodadas plain/kill-switch passaram) e
  `test_lock_core` precisou linkar `runtime/src/hp_wave9.c` nesta
  árvore (símbolo `hp_w9_telem_mult`); `test_wave7` não rodado
  (flaky de concorrência conhecido, arquivo intocado).
- `sh -n` nos 3 scripts alterados OK; strings XML válidas com
  paridade **435 chaves** nos 5 idiomas; `native_call.c` e
  `prefetch.c` syntax OK; `python3 tools/audit_clean_tree.py`:
  **AUDIT PASS** (297 arquivos).
- Não rodado local (sem NDK/Java): compilação Android completa e
  testes Java — CI/revisor cobrem.
