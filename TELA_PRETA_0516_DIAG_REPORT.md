# Tela preta 0.5.15/0.5.16 — diagnóstico e correção (safe mode)

Data: 2026-12-16. Clone: `~/workspace/re7-integra2`, branch
`exp/integra-fila-0516`, HEAD local `0a2f3f3` (0.5.16-exp/code 57).
**Sem bump de versão, sem push, sem build/CI, sem upload** (bump para
0.5.17/code 58 fica para antes do upload, nunca reusar 57).
Diffs locais pré-existentes `Launcher.java` e `docker/Dockerfile`
preservados, não tocados por esta correção.

## Resumo honesto

A causa está provada no nível do **conjunto da regressão** (integração
0.5.15), mas **não isolada num item único**: o log 0.5.16 exportado não
capturou uma sessão apresentando tela preta (ver abaixo), e a telemetria
existente não distingue codegen JIT-deep de waves de runtime. Em vez de
chutar um item e gastar outro teste no celular do Eai, a correção coloca
**todo o conjunto de risco semântico da integração desligado por padrão**
(safe mode), mantendo código, features da fila 0.5.16 e profiler
log-only. Cada item mantém seu kill-switch e pode ser religado **um por
vez** via `debug.re7recomp.env` para bisect, sem rebuild. Se a imagem
voltar, o bisect identifica o culpado depois, com o jogo jogável no
meio; se não voltar, a causa está fora do conjunto gateado e o próximo
log (exportado com a tela preta aberta) decide.

## Evidência

### Log/zip 0.5.16 (extraído)

- `~/workspace/user/files/re7-log-20261216-193828_9_34jx.txt` e
  `re7-diagnostico-20261216-193857_8_cxs2.zip` (extraído p/ `/tmp/diag0516`:
  `MANIFEST.txt`, `config_snapshot.txt`, `resumo.txt`, `etiquetas.txt`,
  `runtime.log`, `mali_crash_log.txt`; manifest: app v0.5.16-exp/code 57,
  gerado 2026-12-16T19:38:57-03:00, nada faltando).
- Sessão curta: Xiaomi `24117RN76L`, Android 16/API 36, MT6789,
  Mali-G57 MC2. Config `res=540 aspect=full interlaced=on fq=1
  tbdrSafe=true dxvk=2.6.9 async=off vram=1800 rumble=2 preset=low
  fps=30 driver=auto hud=true jitPrecompile=true
  jitPrecompileAll=false jitPrecompileWait=false resIdxFix=true cpu=6
  shaders=2`, render `960x432`, driver bundled PanVK faux123 rc17.
- DXVK 2.6.9: `gplAsyncCache=False`, `enableAsync=False`,
  `minSwapchainLatency=False`, `samplerAnisotropy=2`,
  `samplerLodBias=0.50`, `dxgi.maxDeviceMemory=1800`,
  `dxgi.maxSharedMemory=768` (preservados, não tocados).
- `[wave3] contain on memshed on`; `[dynprio] on ... min_presents=1800
  (HP_DYNPRIO=0 off)`.
- Surface em `+00:00.364`; **`paused (surface detached, heap purged)` em
  `+00:03.315`**, durante carga do cache JIT, antes do entry.
- Cache JIT **v7** carregado: `loaded=285079 bytes=445503376
  append_cap_mib=512 stop=eof`; v5 stale mantido (277.828.116 bytes,
  não carregado); migração recusada `reason=target_exists` (v7 já
  existia, sem merge).
- Precompile completo no header: `processed=270706 published=196080
  skip_cached=22991 decode_err=5 compile_err=0 cache_failed=0`;
  `Lazy JIT ready ... 285079 cached functions` em `+00:04.006`; entry
  em `+00:04.006`.
- `[wave3] contain PAUSED (mf 0 paused 1 presents 0 ...)` em
  `+00:04.335`; `CreateWindowExW via 960x432` em `+00:04.556`;
  `[io-cache] save_memcache=on ... pak_cache=on ...`; thermal moderate
  headroom 0.75; `caches synced on exit` em `+00:04.933`; **`exit 0`
  em `+00:04.964`**.
- **Não há** presents/FPS, D3D11CreateDevice, Steam init, leitura de
  save, WASAPI/XAudio2, MF/cutscene, DEVICE_LOST ou fatal nesta sessão.
  A seção DXVK do log exportado (device/swapchain `960x432`, MAILBOX,
  image counts 7/8/8) não tem linhas runtime correspondentes — pode ser
  de sessão anterior/sync de caches; não é prova de presents aqui.
- Logcat: retorno ao Launcher + NPE conhecido
  `deliverResultsIfNeeded ... Bundle.getString ... null` às
  `19:38:40.238`.
- Conclusão: o sintoma relatado pelo Eai na 0.5.16 (tela preta, HUD
  30 FPS/33,2 ms, controles touch) é real, mas **este log é uma sessão
  curta pausada/exitada (`presents=0`, `paused=1`), não a sessão
  apresentando**. A prova da regressão vem do log 0.5.15 apresentando
  preto + persistência do sintoma na 0.5.16 depois do fix de flags
  CALL/RET e do retorno de config (540/low/30/VRAM 1800).

### Comparação 0.5.13 boa × 0.5.15 quebrada

Boa (`re7-log-20261216-112008_0_idik.txt`, v0.5.13-exp/54, `d0bca4c`):
540/full/interlaced on, DXVK 2.6.9 `async=gpl_async`, VRAM 1800,
preset low, FPS 30, render `960x432`; prefetch save `files=2`;
JIT ready 285088 funções em `+00:01.836`; CreateWindow em `+00:02.158`;
SteamAPI_Init `+00:13.240`; D3D11CreateDevice `+00:14.359`;
CreateSwapChain `+00:15.071`;
**`RemoteStorage #13(./win64_save/data00-128.bin) -> 0`** em
`+00:15.143`; primeiro present `+00:15.190`; GetFileSize/FileRead de
`data00-1.bin`/`data000.bin` em `+00:15.282`–`+00:15.310`;
WASAPI/XAudio2 `+00:15.612`–`+00:15.687`; depois menu/MF/gameplay.

Quebrada (`re7-log-20261216-161618_5_u5b2.txt`, v0.5.15-exp/56):
720/full/interlaced auto, VRAM 2048, preset balanced, FPS 48, render
`1280x576`; prefetch save `files=0`; cache JIT v6
`loaded=285079 bytes=400892820`; CreateWindow `1280x576` em
`+00:02.554`; muitas linhas `[wave13 neon-copy]` no loading;
SteamAPI_Init `+00:19.276`; D3D11CreateDevice `+00:20.615`;
CreateSwapChain `+00:21.843`;
`[wave13 dircache] stat hit 783 miss 242 ... ttl 250ms` em `+00:21.937`;
**linha-chave: `[steam] RemoteStorage #13(./win64_) -> 0`** em
`+00:21.986` — caminho truncado exatamente em 8 caracteres; depois
presents a ~42–48 FPS por ~64 s (1000+ presents), spike profiler com
`io=0 remote=0 mf=0`, CPU residual, pace dominante (guest idle
apresentando preto, não carregando); **nunca** aparecem GetFileSize
`#15`, FileRead de save, WASAPI/XAudio2 ou MF/intro; `paused (surface
detached, heap purged)` só em `+01:04.848`, na saída do usuário.

### Causa provada (nível conjunto) e descartes

- A truncagem `./win64_` aparece **só** na sessão 0.5.15 em todos os
  `re7-log-*.txt` do workspace; todas as outras ocorrências têm o
  caminho completo. Em `runtime/src/steam.c` o handler
  FileExists/FilePersisted usa `fn = AS(1)` (ponteiro direto p/ string
  guest) e loga `RemoteStorage #%d(%s)` — não é truncagem do logger
  (outras linhas longas intactas). A string guest já chegou
  truncada/corrompida, ou foi construída errada pelo guest/JIT/HLE, e
  depois disso o guest nunca progride para `#15`/FileRead/áudio/MF.
  Logo: **corrupção/misexecução do guest ou worker travado entre
  FileExists e a próxima etapa**, não falha de present/surface/
  swapchain (presents contínuos, swapchain criada; preto é conteúdo/
  estado do guest).
- Diff `d0bca4c..HEAD`: 100 arquivos, 20.873 inserções, 691 deleções.
  A regressão entrou na integração 0.5.15 (JIT-deep cherry-pick,
  gargalos 0.5.14, profiler, IO LRU, tbdr 4/6/7, waves 2–13); a fila
  0.5.16 (perfis/resumo/etiquetas/zip/volume) é posterior ao primeiro
  sintoma e não pode ser a causa original.
- Descartados como causa única: preset/VRAM/resolução (0.5.16 voltou a
  540/low/30/VRAM 1800 e o sintoma persistiu); flags CALL/RET (fix
  anterior restaurou barreiras + flush NT + cache v7 sem semear v6, e
  a 0.5.16 continuou preta); surface nula no resume (tratado no fix
  anterior; log 0.5.16 não prova sessão apresentando sem surface);
  NPE do Launcher (capturado pelo framework, não explica 64 s de
  presents pretos); falha de present/swapchain (presents existem).
- Ativos e logados na sessão quebrada: neon-copy (44 linhas),
  spike-prof, dynprio protect, xinput poll cache, contain/memshed
  armados (sem shed/defer logado), dircache, io-cache armado.
  Silenciosos ativos: codegen JIT-deep (fusão estendida, DFE completo,
  direct-link), pak cache reads, scratch, tick/yield, idle poll,
  handle free-list, log fast path, waits novos, aux gate, backpressure
  de precompile. Auditoria de código item a item (fusão cc, DFE,
  direct-link/arena, NEON copy, pak cache, dircache, scratch, dynprio,
  waits, profiler, steam) não encontrou bug óbvio isolável — daí o
  safe mode em vez de chute.

## Correção aplicada (local, sem bump/push/build/upload)

### 1. JIT-deep desligado por padrão — `jit/src/lower.rs`, `jit/src/arena.rs`

- Novo `jit_deep_enabled()`: **off por padrão**, religável com
  `W64_JIT_DEEP=1`, logado uma vez
  (`[jit] jit-deep codegen off (W64_JIT_DEEP; default off = 0.5.13
  lowering)`).
- Fusão: só CMP/TEST (provado na 0.5.13); produtores
  SUB/ADD/AND/OR/XOR/INC/DEC só com deep on.
- DFE novo (ADC/SBB/MUL/CLC/STC/CMC/PTEST/SHLD/SHRD/RCL/RCR + IMUL
  1-op): só gateado com deep on. Em safe mode `flag_live()` retorna
  sempre `true`, ou seja, toda definição de flag gateada por esse
  helper é emitida incondicionalmente, igual ao lowering 0.5.13
  (inclui SAHF em `lower_ext.rs`, sem tocar esse arquivo). DFE básico
  em `set_*_flags` (lê `cur_live_flags` direto) inalterado.
  `compute_function_usage` coerente: sem deep, esses mnemônicos contam
  como uses/writes flags.
- Direct-link site cache: só com deep on (e `W64_JIT_DIRECT_LINK!=0`).

### 2. Cache JIT v8 — `jit/src/cache.rs`

- `CACHE_VERSION` 7→8, magic `RE2JIT08`. Os arquivos v6/v7 no celular
  contêm records compilados pelo lowering deep suspeito, appendados
  sobre a base v5 migrada (record posterior vence no load) — **nunca
  mais carregam nem migram**; v7/v6 viram só lista de VAs do
  stale-manifest (recompilados com lowering safe).
- Geração anterior continua **v5** (provada 0.5.13): cache v5 migra
  verbatim e bundle AOT v5 continua carregando como fallback — safe
  mode começa quente, não frio.
- Filename do cache mutável ganha marcador `d1` quando deep on
  (`-r{reload}d1-h...`), para records deep nunca serem carregados por
  sessão safe (e vice-versa). Safe mode mantém o nome v8 puro.

### 3. Safe mode de runtime — `android/native/android_main.c`

- `safe_mode_defaults()` chamada em `SDL_main` logo após
  `env_from_property()`: `setenv(NAME,"0",0)` (nunca sobrescreve valor
  explícito da property) para: `HP_NEON_COPY`, `HP_DIRCACHE`,
  `HP_IO_CACHE` (pak + save memcache), `HP_DYNPRIO`, `HP_IDLE_POLL`,
  `HP_YIELD_BACKOFF`, `HP_TICK_CNTVCT`, `HP_INPUT_POLL_CACHE`,
  `HP_SCRATCH`, `HP_CONTAIN`, `HP_MEMSHED`, `HP_FRAME_RELIEF`,
  `HP_TRANSITION_CLEANUP`, `HP_AUX_SPIKE_GATE`, `HP_THERMAL_AUX_GATE`,
  `HP_LOCK_LOG_FAST`, `HP_LOCK_HANDLE_FAST`, `HP_AUDIO_POOL`,
  `HP_MF_FBUF_POOL`, `HP_COMPILE_BACKPRESSURE`, `HP_AUX_CONC`,
  `HP_LOG_EARLYOUT`, `HP_W8_MF_RELEASE`.
- Linha de log `[safemode] integration semantic-risk items off by
  default (...; re-enable one via debug.re7recomp.env NAME=1)` após
  `W64_LOGFILE` ser setado.
- Ficam ligados: profiler spike (log-only), features da fila 0.5.16
  (perfis/resumo/etiquetas/zip/volume), prefetch e affinity
  (pré-existentes na 0.5.13), e todos os caminhos provados.
- Regras absolutas respeitadas: nenhum toque em
  ResizeBuffers/swapchain/resolução/tamanho da SurfaceView/`re7.exe`;
  VRAM 1800, `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF,
  MP4 via AMediaCodec e `mali_crash_log.txt` preservados.

### Arquivos tocados por esta correção

- `jit/src/lower.rs` — gate `W64_JIT_DEEP`, fusão, DFE, `flag_live`.
- `jit/src/arena.rs` — direct-link só com deep; teste pula em safe mode.
- `jit/src/cache.rs` — cache v8, marcador `d1`, stale-manifest v7,
  testes de migração atualizados.
- `android/native/android_main.c` — `safe_mode_defaults()` + log.
- (Pré-existentes, não meus: `Launcher.java`, `docker/Dockerfile`.)

## Testes locais

- `cargo test` em `jit/`: **40 passed, 0 failed** em safe mode
  (default) e **40 passed, 0 failed** com `W64_JIT_DEEP=1`.
- Harness host do safe mode (função extraída do `android_main.c`,
  `gcc -Wall -Wextra -Werror`): override explícito
  `HP_NEON_COPY=1` preservado; demais defaults `0` aplicados — OK.
- Harnesses host das waves/IO (sessão de diagnóstico, ASan/UBSan):
  wave2/3/6/7/8/9/10/12/13, io_cache e lock_core — todos OK (código
  das waves não foi alterado; só o default muda).
- `git diff --check`: limpo.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (205 files clean)**.
- **Sem SDK Android local**: nenhum compile Android foi feito nem
  fingido; prova de build é CI, após o "sobe" do Eai e bump
  0.5.17/code 58. FPS/imagem só o teste no celular prova.

## Próximo teste (um só, essencial)

Instalar a próxima build (0.5.17/58, após bump) e abrir o jogo até o
menu. Observar no log, nesta ordem:

1. `[safemode] integration semantic-risk items off by default ...`
2. `[jit] jit-deep codegen off ...` e `[jit] direct-link site cache off`
3. Cache **v8**: migração do v5 (`cache migrated ... re2jit-v5-... ->
   re2jit-v8-...`) ou load v8; v6/v7 só como `keeping stale ... not
   loaded by this version`.
4. `RemoteStorage #13(./win64_save/data00-128.bin)` com caminho
   **completo**, seguido de `#15`/FileRead de save, WASAPI/XAudio2 e
   MF/menu — a sequência da sessão boa 0.5.13.
5. Imagem do jogo aparecendo (não só HUD/controles).

Se continuar preto: exportar o log/zip **com a tela preta ainda aberta**
(não sair antes — foi o que faltou na 0.5.16) e a causa está fora do
conjunto gateado (candidatos restantes: perfis de save/sync, prefetch,
profiler, config DXVK sampler, scheduling/boost do precompile, overlay
do launcher). Se a imagem voltar: religar **um** item por vez via
`debug.re7recomp.env` (`NOME=1`; JIT-deep é `W64_JIT_DEEP=1`, cache
`d1` separado) até o sintoma voltar — esse é o culpado, e só ele fica
desligado.

## Ressalvas honestas

- Item culpado **não isolado**; safe mode é contenção provada por
  regressão + corrupção guest, não identificação do item. Custo:
  otimizações da integração ficam desligadas até o bisect religar as
  inocentes — FPS pode voltar ao nível 0.5.13, sem promessa de ganho.
- O log 0.5.16 não capturou a sessão apresentando; se o sintoma da
  0.5.16 tiver causa diferente da 0.5.15, o safe mode pode não bastar
  — o passo 5 acima e o log com tela aberta decidem.
- Prefetch save `files=0` nas sessões quebradas vs `files=2` na boa
  continua sem explicação fechada (saves ausentes/movidos?); sozinho
  não explica a truncagem nem o preto eterno, mas vale conferir se os
  saves estão no lugar esperado após o próximo teste.
