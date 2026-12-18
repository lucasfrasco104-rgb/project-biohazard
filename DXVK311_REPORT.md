# Build 1.0.4 / code 76 — DXVK 3.1.1 oficial (opção de teste)

Base: `exp/integra-fila-0516` @ `e0a4a2e` (1.0.3/code 75, DXVK 2.7.1
local, não subiu — por isso o bump novo, version/code nunca reusados).
**Local, sem push, nada no repo público, sem release.** Upload só com
ordem explícita do Eai, depois da revisão independente.

Backend novo **opcional**: DXVK **3.1.1 upstream oficial**
(doitsujin/dxvk, tag `v3.1.1`, commit pinado
`b1a1c99ab52b687cf950d62c88bc2fa316b41663`, tag anotada
`1e0f92318d6ec7b7286e050d9e24fd01a2d09c92`, conferido com
`git ls-remote`). Padrão continua **3.2.1 + FristOneRR** (definitivo
6.0.4), fallback automático continua **2.6.9 → 1.9.2**, nenhum
backend/driver removido, preset Mali intocado. Sem promessa de FPS:
ganho esperado zero no celular do Eai; valor é diagnóstico/comunidade
(ordem dele: colocar todas as versões mesmo demorando). Funcional só
após CI verde + teste no celular.

Valores travados intactos: `samplerLodBias=0.00` (emitido também na
3.1.1), `useEarlyDiscard=False` (2.6.9; chave inexistente na 3.1.1
upstream — não emitida, ver abaixo), VRAM 1800, GPL off, 5 flags
OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8` intocado,
ResizeBuffers/resolução/swapchain/`re7.exe` intocados (só o gate já
autorizado `HP_SWAPCHAIN_MAX3`, mesmo da 2.6.9/3.2.1/2.7.1).

## 1) Fonte, prepare, empacotamento

Mesmo padrão dos outros backends (compilar da fonte pinada):
`tools/fetch_deps.sh` clona doitsujin/dxvk em `third_party/dxvk-311`,
checkout do commit pinado, submodules `include/vulkan`,
`include/spirv`, `include/native/directx`, `subprojects/dxbc-spirv`
(+ `spirv_headers` dele) — mesmo conjunto da 3.2.1; sem
libdisplay-info (`wsi_edid.cpp` stubado como nos outros).

Novos: `gfx/dxvk/prepare_311.py`, `gfx/dxvk/CMakeLists_311.txt` +
`gfx/dxvk_311/CMakeLists.txt`, `gfx/dxvk/hp_wsi_311.cpp`,
`libhp_dxvk_311.so` em `android/native/CMakeLists.txt`,
`tools/build.sh` (prepare), `tools/build_android_so.sh` (target +
cópia fatal se faltar) e gate no CI
(`.github/workflows/build-lazy-apk.yml` exige o .so no APK).

`prepare_311.py` é cópia quase literal do `prepare_321.py` (diff
módulo renomeação 321→311/3.2.1→3.1.1 = só o cabeçalho; idem
`CMakeLists_311.txt` e `hp_wsi_311.cpp`, este idêntico módulo nome —
a interface WsiDriver da 3.1.1 é a mesma da 3.2.1, com
`saveWindowState`/`restoreWindowState`). A avaliação prévia
(40/40 âncoras do `prepare_321.py` contra a v3.1.1) se confirmou:
rodado em modo fatal contra a árvore real pinada + submodules,
**todas as âncoras casaram, 22 shaders listados, sweep de
pipeline-cache limpo** (glslangValidator local é stub — só valida
âncoras; CI compila os shaders de verdade).

Patches herdados da 3.2.1: hook de driver custom (PanVK/adrenotools),
log → runtime.log, semáforo/evento/CloseHandle do host, WSI HP
registrada, stub EDID, tracking de geração de surface, ignorar
`VK_SUBOPTIMAL_KHR`, cap `HP_SWAPCHAIN_MAX3`, cap de chunk 32 MiB,
logger único, VkPipelineCache persistente em **`dxvk311_cache/`**
(nunca mistura com 269/271/321) com todos os call-sites
`vkCreate*Pipelines` ligados (contagens exatas da 3.2.1 + sweep final
fatal se sobrar `VK_NULL_HANDLE`).

**kfail470 portado**: a 3.1.1 tem `formatsAreBufferCopyCompatible`
(`src/dxvk/dxvk_context.cpp`, mesmos call-sites da 3.2.1), então o
remap R11G11B10→RGBA16F do passo 14 do `prepare_321.py` foi portado
igual, com o mesmo gate do host (Mali + FristOneRR efetivo +
backend 3.1.1/3.2.1, kill-switch `HP_R11G11B10_RGBA16F=0`). Diferente
da 2.7.1, onde o remap não foi portado por falta dessa função.

## 2) Seleção, fallback, log (as armadilhas)

- Loader (`runtime/src/native_call.c`): ramo explícito `"3.1"`/
  `"311"` → `libhp_dxvk_311.so` **antes** do ramo `"3.2"`/`"321"` e
  do default genérico 3.2.1 (senão cairia na 3.2.1 em silêncio).
  Fallback pedido → 2.6.9 → 1.9.2 igual aos outros; como o fallback
  mascara falha de dlopen, o log prova pelo nome:
  `[dxvk-loader] requested backend '3.1.1' -> libhp_dxvk_311.so`,
  `[dxvk-loader] loaded DXVK backend: 3.1.1 from libhp_dxvk_311.so`
  e `[dxvk] effective backend=3.1.1 requested=3.1.1 ...` em
  `android_main.c` (identidade vem do backend carregado, parse
  `"3.1"` antes de `"3.2"`/genéricos).
- **Requisitos Vulkan/driver**: a 3.1.1 exige o mesmo conjunto da
  3.2.1 (conferido em `dxvk_device_info.cpp` da v3.1.1: Vulkan 1.3,
  `VK_KHR_maintenance5`/`maintenance6`, `VK_KHR_load_store_op_none`,
  `VK_EXT_depth_clip_enable`, `VK_EXT_robustness2` obrigatórios).
  Por isso pedido explícito 3.1.1 recebe o **mesmo tratamento** da
  3.2.1, não o opt-out da 2.7.1: o probe em `vk_driver.cpp`
  (`wantDxvk321` = "precisa do conjunto 3.x") rejeita candidato sem
  os requisitos enquanto houver fallback, e se o driver efetivo
  ainda não tiver (`RE2_VK_DXVK321_OK=0`), `android_main.c` faz
  downgrade pra 2.6.9 **com log nomeando a 3.1.1**
  (`fallback=dxvk311-requirements` na linha de backend efetivo) —
  falha não é mascarada como 3.1.1 funcionando, nem vira crash de
  device creation dentro do jogo.
- Launcher: botão DXVK cicla `1.9.2 → 2.6.9 → 1.10.3-async →
  3.2.1 → 2.7.1 (teste) → 3.1.1 (teste) → …`. Default/preset
  inalterados.
- Cache próprio `dxvk311_cache/` (pipeline + shader cache,
  `DXVK_SHADER_CACHE_PATH` existe na 3.1.1) em prefetch, AutoBackup,
  tamanho/limpeza de cache do launcher. Nada é apagado na troca de
  backend.
- Nome do backend: `3.1.1` (`gfx/hp_d3d11.cpp`, `HP_DXVK_VER_311`,
  com branch de cache própria antes das da 2.7.1/3.2.1).

## 3) Chaves de conf: só as que existem na 3.1.1

Conferido no fonte v3.1.1 (`dxvk_options.cpp`, `d3d11_options.cpp`,
`dxgi_options.cpp`). Bloco comum (disableMsaa, maxTessFactor=8,
relaxedBarriers, maxFrameLatency) + `dxgi.hideNvidiaGpu` no modo
System (chave real upstream, igual 3.2.1/2.7.1). Bloco 3.1.1:
`dxvk.enableGraphicsPipelineLibrary=False` (GPL off, regra do dono),
`dxvk.numCompilerThreads`, `dxvk.enableDescriptorHeap=False` e
`dxvk.enableDescriptorBuffer=False` (existem na 3.1.1, pinados off
como na 3.2.1), `d3d11.samplerLodBias=0.00` (travado, override A/B
igual), `d3d11.forceSampleRateShading=False`, VRAM 1800/768 Mali.
Só Mali: `dxvk.tilerMode=True` (hipótese TBDR),
`dxvk.enableNvRawAccessChains=False` (existe na 3.1.1; extensão
NVIDIA), `d3d11.samplerAnisotropy=1` (override igual).

**Não existem na 3.1.1 e NÃO são emitidas**:
`dxvk.enablePresentTiming` e `dxvk.zeroShaderScratchMemory` (só
3.2.1 — diferença real entre os blocos), `dxvk.gplAsyncCache`,
`dxvk.enableAsync`, `dxvk.framePace`, `dxvk.minSwapchainLatency`,
`dxvk.useEarlyDiscard` (travado False na 2.6.9; sem controle
equivalente — se a folhagem branca voltar só na 3.1.1, é candidata),
`d3d11.floatControls` (não emitido pra 3.1.1, igual 3.2.1),
`d3d11.invariantPosition`, `d3d11.zeroWorkgroupMemory`,
`d3d11.ignoreGraphicsBarriers`.

## 4) Riscos honestos

- **Requisitos Vulkan**: mesmo conjunto pesado da 3.2.1 (acima). No
  Mali-G57 ela só cria device onde a 3.2.1 já cria (FristOneRR
  v4.0.1 provado); com rc17/System sem o conjunto, o downgrade
  logado pra 2.6.9 acontece antes do jogo — o log denuncia pelo
  nome, não é falha silenciosa.
- **kfail470**: remap portado, mas o panic em si nunca foi provado
  corrigido nem na 3.2.1 (na sessão 6.0.4 ele voltou e foi
  não-fatal: Kraid off, jogo continuou). Na 3.1.1 o comportamento
  esperado é o mesmo da 3.2.1; só o teste no celular diz.
- Sem SDK/NDK/Java local: **sem compilação APK local**; CI é a prova
  de build e o celular do Eai é a prova de funcionamento.

## 5) Strings, versão

String nova `dxvk_311` + `caption_dxvk` atualizada nos **5 idiomas**
(pt-BR, mandarim, inglês, espanhol, alemão), paridade conferida
(429 chaves). Bump único: **1.0.4 / code 76**. Notice em
`THIRD_PARTY_NOTICES.md`; nota curta no `AGENTS.md`.

## 6) Testes locais (programador; CI é a prova de build)

- `prepare_311.py` contra a árvore real v3.1.1 pinada (submodules
  reais): âncoras todas casaram, 22 shaders, sweep limpo.
- Syntax-check host (`g++ -fsyntax-only`, defines/includes do CMake
  311) de **199 arquivos** (fontes do backend incl. dxbc-spirv +
  `hp_wsi_311.cpp` + `hp_d3d11.cpp`): **todos limpos** (headers de
  shader gerados são stub local; CI compila os shaders de verdade
  com glslangValidator).
- Testes host C existentes: 16/17 PASS de primeira (sched,
  audio_prio, drs_shadow, hotpath, wave2/3/6/8/9/10/12/13,
  lock_core, TestFpsMeter, + wave4 com `hp_wave4.c` e io_cache com
  `io_cache.c`/gnu11). `test_wave7` é flaky de concorrência sob
  carga (assert `g_max_active == 1`; passou 2 de 3 reruns com o
  syntax-check rodando em paralelo e 3/3 com a máquina livre;
  arquivo intocado por esta mudança).
- `sh -n` nos 3 scripts alterados OK; strings XML válidas com
  paridade **429 chaves** nos 5 idiomas; `native_call.c` e
  `prefetch.c` syntax OK; `python3 tools/audit_clean_tree.py`:
  **AUDIT PASS**.
- Não rodado local (sem NDK/Java): compilação Android completa e
  testes Java — CI/revisor cobrem.
