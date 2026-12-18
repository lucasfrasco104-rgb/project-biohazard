# Build 1.0.12 / code 84 — DXVK 2.6.2 oficial (opção de teste)

Base: `exp/integra-fila-0516` @ `279b740` (1.0.11/code 83, backend
2.7.0 aprovado). **Local, sem push, nada no repo público, sem
release.** Upload só com ordem explícita do Eai, depois da revisão
independente. Décima (última) nova da fila de 10 backends.

Backend novo **opcional**: DXVK **2.6.2 upstream oficial**
(doitsujin/dxvk, tag `v2.6.2`, commit pinado
`9d6f54a1ade20d1d27dd421024717a636f3d8c68`, tag anotada
`e2373f9421f2c70583aea75c54219fbdcd67959c`, conferido com
`git ls-remote`). Padrão continua **3.2.1 + FristOneRR** (definitivo
6.0.4), fallback automático continua **2.6.9 → 1.9.2**, nenhum
backend/driver removido, preset Mali intocado. Sem promessa de FPS:
funcional só após CI verde + teste no celular do Eai.

Valores travados intactos: `samplerLodBias=0.00` (emitido também na
2.6.2), `useEarlyDiscard=False` (2.6.9; chave inexistente na 2.6.2
upstream — não emitida, ver abaixo), VRAM 1800, GPL off, 5 flags
OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8` intocado,
ResizeBuffers/resolução/swapchain/`re7.exe` intocados (só o gate já
autorizado `HP_SWAPCHAIN_MAX3`, mesmo da 2.6.9/3.2.1).

## 1) Fonte, prepare, empacotamento

Mesmo padrão dos outros backends (compilar da fonte pinada, nunca
binário): `tools/fetch_deps.sh` clona doitsujin/dxvk em
`third_party/dxvk-262`, checkout do commit pinado, submodules
`include/vulkan`, `include/spirv`, `include/native/directx` (sem
dxbc-spirv: na 2.6.2 o compilador DXBC ainda é o `src/dxbc`
in-tree; sem libdisplay-info: `wsi_edid.cpp` stubado como nos
outros).

Novos: `gfx/dxvk/prepare_262.py`, `gfx/dxvk/CMakeLists_262.txt` +
`gfx/dxvk_262/CMakeLists.txt`, `gfx/dxvk/hp_wsi_262.cpp`,
`libhp_dxvk_262.so` em `android/native/CMakeLists.txt`,
`tools/build.sh` (prepare), `tools/build_android_so.sh` (target +
cópia fatal se faltar) e gate no CI
(`.github/workflows/build-lazy-apk.yml` exige o .so no APK).

`prepare_262.py` é baseado no `prepare_270.py`. Rodado em modo
fatal contra a árvore real pinada + submodules: **todas as âncoras
casaram, 55 shaders listados, sweep de pipeline-cache limpo**
(glslangValidator local é stub — só valida âncoras; CI compila os
shaders de verdade).

Diferença de âncora vs 2.7.0: a 2.6.2 **não** tem sites
`vkCreate*Pipelines` em `dxvk_device.cpp` (chegaram depois no
upstream); em compensação os sites de meta/HUD/swapchain-blitter
passam `VK_NULL_HANDLE` na mesma linha, então foram **todos**
ligados no cache próprio (meta objects capturam o handle do device
no ctor — são `Lazy`, criados depois do ctor do `DxvkDevice`, com
`hpPipelineCache()` já válido). O sweep final foi reforçado pra
pegar `VK_NULL_HANDLE` também na linha seguinte à chamada.

Patches: hook de driver custom (PanVK/adrenotools), log →
runtime.log, semáforo/evento/CloseHandle do host, WSI HP registrada,
stub EDID, tracking de geração de surface, ignorar
`VK_SUBOPTIMAL_KHR`, cap `HP_SWAPCHAIN_MAX3`, cap de chunk 32 MiB,
locks de import, logger único, VkPipelineCache persistente em
**`dxvk262_cache/`** (nunca mistura com 269/270/271/321) com
**todos** os call-sites `vkCreate*Pipelines` ligados (sweep final
fatal se sobrar `VK_NULL_HANDLE`).

`hp_wsi_262.cpp` = `hp_wsi_271.cpp` (interface WsiDriver idêntica
na v2.6.2: sem `saveWindowState`/`restoreWindowState`,
`leaveFullscreenMode` com `bool` extra — conferido no
`wsi_platform.h` pinado) com geração de surface própria
**0xB000**, sem colidir com 0x1000–0xA000 dos outros backends
(192=0x1000, 269/271/311/321=0x2000, 1103=0x3000, 173=0x4000,
172=0x5000, 155=0x6000, pan=0x7000, 320=0x8000, 310=0x9000,
270=0xA000).

## 2) Seleção, fallback, log (as armadilhas)

A armadilha desta versão: o ramo genérico `'2'` da 2.6.9 casaria
com `"2.6.2"`, e a identidade genérica `"2.6"` idem. Por isso o
match exato `"2.6.2"`/`"262"` vem **antes** do genérico em todo
lugar (`"262"` não colide com `"269"`):

- Loader (`runtime/src/native_call.c`): ramo explícito
  `"2.6.2"`/`"262"` → `libhp_dxvk_262.so` antes do genérico `'2'`
  → 2.6.9. Fallback pedido → 2.6.9 → 1.9.2 igual aos outros; como
  o fallback mascara falha de dlopen, o log prova pelo nome:
  `[dxvk-loader] requested backend '2.6.2' -> libhp_dxvk_262.so`,
  `[dxvk-loader] loaded DXVK backend: 2.6.2 from libhp_dxvk_262.so`
  e `[dxvk] effective backend=2.6.2 requested=2.6.2 ...` em
  `android_main.c` (identidade vem do backend carregado, parse
  exato `"2.6.2"` antes do genérico `"2.6"`).
- Parse de pedido em `android_main.c` e `vk_driver.cpp`: opt-out
  próprio `"2.6.2"`/`"262"` do probe/downgrade de requisitos 3.x
  nos dois (o `'2'` genérico já optava fora, mas o `"262"` pelado
  não começa com o ramo certo em todo caminho — explícito é
  seguro). `RE2_VK_DXVK321_OK` continua só pra pedido
  3.2.1/default e pros 3.x que compartilham o conjunto.
- Launcher: botão DXVK cicla `… → 3.1.0 → 2.7.0 → 2.6.2 (teste) →
  1.9.2`. Default/preset inalterados.
- Cache próprio `dxvk262_cache/` em prefetch, AutoBackup,
  tamanho/limpeza de cache do launcher. Nada é apagado na troca de
  backend. Upstream 2.6.2 não tem env de shader cache; só o
  `DXVK_STATE_CACHE_PATH` do patch de VkPipelineCache.
- Nome do backend: `2.6.2` (`gfx/hp_d3d11.cpp`, `HP_DXVK_VER_262`,
  com branch de cache própria antes do `#else` que cairia na raiz).

## 3) Chaves de conf: só as que existem na 2.6.2

Conferido no fonte v2.6.2 (`dxvk_options.cpp`, `d3d11_options.cpp`,
`dxgi_options.cpp`, `d3d11_device.cpp`). Bloco comum (disableMsaa,
maxFeatureLevel=11_0, maxTessFactor=8, relaxedBarriers,
maxFrameLatency) + `d3d11.floatControls` (existe na 2.6.2; na
3.2.1 não) + `dxgi.hideNvidiaGpu` no modo System (chave real
upstream, igual 2.7.0/2.7.1/3.2.1; exclusão do bloco comum
atualizada). Bloco 2.6.2: `dxvk.enableGraphicsPipelineLibrary=False`
(GPL off, regra do dono), `dxvk.numCompilerThreads`,
`d3d11.samplerLodBias=0.00` (travado, override A/B igual),
`d3d11.forceSampleRateShading=False`, VRAM 1800/768 Mali. Só Mali:
`dxvk.tilerMode=True` (hipótese TBDR), `d3d11.samplerAnisotropy=1`
(override igual), `d3d11.invariantPosition=False` (kill-switch
`HP_DXVK_NO_INVPOS=0`, mesma semântica da Mali 2.6.9).

**Não existem na 2.6.2 e NÃO são emitidas**: `dxvk.gplAsyncCache`,
`dxvk.enableAsync`, `dxvk.framePace`, `dxvk.minSwapchainLatency`,
`dxvk.useEarlyDiscard` (travado False na 2.6.9; sem controle
equivalente — se a folhagem branca voltar só na 2.6.2, é candidata),
`d3d11.zeroWorkgroupMemory`, `d3d11.ignoreGraphicsBarriers`
(exclusão atualizada pra incluir a 2.6.2),
`dxvk.enableDescriptorBuffer` (chegou depois da 2.6.2; na
2.7.0/2.7.1 existe e é pinado off — aqui nem a chave existe),
`dxvk.enableDescriptorHeap`/`enablePresentTiming`/
`enableNvRawAccessChains`/`zeroShaderScratchMemory` (só 3.x).

## 4) Riscos honestos

- **Requisitos Vulkan**: 2.6.2 pede Vulkan 1.3
  (`appInfo.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, 0)` em
  `dxvk_instance.cpp`), mas **não exige `VK_KHR_maintenance5`**:
  conferido no fonte v2.6.2 — é opcional, gateado por
  `supports(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)` em
  `dxvk_adapter.cpp`, com caminho de fallback em
  `dxvk_device.cpp` ("maintenance5 is not supported, but...").
  `load_store_op_none`/`maintenance7` também opcionais. É o
  conjunto de requisitos mais leve da era 2.6/2.7 — ainda assim
  pode não criar device no PanVK/Mali-G57; nesse caso o log
  mostra o erro e/ou o fallback do loader pra 2.6.9 (nome no log
  denuncia). Sem downgrade prévio de requisitos: igual à
  2.7.0/2.7.1, ela não entra no conjunto 3.x.
- **kfail470 não portado**: conferido no fonte v2.6.2 —
  `formatsAreBufferCopyCompatible` não existe na 2.6.2 (grep zero
  em `src/`), mesmo bloqueio da 2.7.0/2.7.1; portar o remap
  R11G11B10→RGBA16F sem auditar os caminhos de cópia
  upload/readback dela seria chute com risco de corrupção. Com
  2.6.2 + Mali + FristOneRR o `android_main` loga o aviso
  (`remap NOT applied (not ported to 2.6.2)` + campo `dxvk262=%d`
  na linha do guard); a classe de panic do Kraid pode voltar (na
  sessão 6.0.4 foi não-fatal: Kraid off, jogo continuou).
- Sem SDK/NDK/Java local: **sem compilação APK local**; CI é a prova
  de build e o celular do Eai é a prova de funcionamento.

## 5) Strings, versão

String nova `dxvk_262` + `caption_dxvk` atualizada nos **5 idiomas**
(pt-BR, mandarim, inglês, espanhol, alemão), paridade conferida
(437 chaves). Bump único: **1.0.12 / code 84**. Notice em
`THIRD_PARTY_NOTICES.md`; nota curta no `AGENTS.md`.

## 6) Testes locais (programador; CI é a prova de build)

- `prepare_262.py` contra a árvore real v2.6.2 pinada (submodules
  reais): âncoras todas casaram, 55 shaders, sweep limpo (incl.
  linha seguinte), `dxvk262_cache` presente na árvore preparada.
- Parse do loader provado com harness compilado do código real
  extraído de `native_call.c`: `2.6.2`/`262` → `libhp_dxvk_262.so`,
  `2.6.9`/`269`/`2` → 269, `2.7.0`/`270` → 270, `2.7.1`/`2.7` →
  271, `3.2.1`/vazio/NULL → 321 (padrão), `3.2.0` → 320,
  `3.1.0` → 310, `3.1.1` → 311, `1.9.2` → 192, `1.10 Mali` → pan,
  `1.10.3-async` → 1103, `1.7.3`/`1.7.2`/`1.5.5` → 173/172/155 —
  21/21 OK.
- `sh -n` nos 3 scripts alterados OK; strings XML válidas com
  paridade **437 chaves** nos 5 idiomas;
  `python3 tools/audit_clean_tree.py`: **AUDIT PASS** (307 arquivos).
- Syntax-check host (`g++ -fsyntax-only`, defines/includes do CMake
  262) de **153 arquivos** (151 fontes do backend + `hp_wsi_262.cpp`
  + `hp_d3d11.cpp`): **153/153 limpos** (headers de shader gerados
  são stub local; CI compila os shaders de verdade com
  glslangValidator). CMake configura via wrapper `add_subdirectory`,
  `HP_DXVK_VER_262=1` nas flags.
- Testes host C existentes: **16 PASS** (sched, audio_prio,
  drs_shadow, hotpath, wave2/3/4/6/8/9/10/12/13, lock_core,
  io_cache, TestFpsMeter; wave4 plain + kill-switch).
  `test_wave7` não rodado (flaky de concorrência conhecido,
  arquivo intocado).
- `native_call.c` e `prefetch.c` syntax OK com `-D__ANDROID__` +
  includes do `android/native`.
- Não rodado local (sem NDK/Java/SDK): compilação Android completa,
  syntax de `android_main.c`/`vk_driver.cpp` (headers SDL/Android
  ausentes) e testes Java — CI/revisor cobrem.
