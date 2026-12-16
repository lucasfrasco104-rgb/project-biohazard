# Tela preta 0.5.15/0.5.16 — isolamento de suspeitas (substitui o safe-mode amplo)

Data: 2026-12-16. Clone: `~/workspace/re7-integra2`, branch
`exp/integra-fila-0516`. Correção preparada sobre a 0.5.16-exp/code 57;
após o "Sobe" do Eai, bump para **0.5.17-exp/code 58** (nunca reusar 57)
e base reconciliada no remoto `ee6d940` (fixes CI Dockerfile mirror AWS
+ `Launcher.java` credit órfão já estavam no remoto; diff local idêntico,
não duplicado nem revertido). Commit local aguardando revisão
independente antes do push. Base da evidência:
`TELA_PRETA_0516_DIAG_REPORT.md` (lido primeiro).

Pedido do Eai: ver quais mudanças da integração podem ter ocasionado a
tela preta e tirar **só elas**, mantendo o resto das
otimizações/features **ligado**. Este relatório faz isso: o safe-mode
amplo anterior (23 flags off por padrão) foi reduzido ao menor conjunto
defensável — **4 suspeitas** — e todo o resto voltou a ligar.

## Evidência que guia o corte

- 0.5.13-exp `d0bca4c` abria; integração 0.5.15 (`faa4655`) quebrou;
  0.5.16 mesmo sintoma (tela preta, só HUD/contador, presents vivos).
- Linha-chave 0.5.15: `[steam] RemoteStorage #13(./win64_) -> 0` —
  caminho truncado em exatamente **8 caracteres**, única ocorrência em
  todos os logs; na 0.5.13 boa, `#13(./win64_save/data00-128.bin) -> 0`
  completo, seguido de `#15`/FileRead de save, WASAPI/XAudio2, MF/menu.
- Na quebrada o guest **nunca** chega a save-read/áudio/MF; presents a
  ~42–48 FPS por ~64 s = guest idle apresentando preto. Logo o defeito
  está **antes/no caminho até o #13**: corrupção/misexecução do guest
  ou dado/metadado errado alimentando o guest. Não é present/swapchain.
- Critério de suspeita (mecanismo + temporalidade): entra no conjunto
  OFF só item da integração que (a) escreve memória do guest ou executa
  o guest de outro jeito, ou (b) entrega dado/metadado errado que o
  guest consome antes do #13. Item que só roda depois do #13, que nunca
  disparou no log quebrado, ou que é host-only/telemetria, fica **ON**.

## Suspeitas TIRADAS (off por padrão, kill-switch p/ bisect)

| # | Suspeita | Mecanismo plausível | Religar (bisect) |
|---|---|---|---|
| 1 | **JIT-deep**: fusão estendida (SUB/ADD/AND/OR/XOR/INC/DEC→Jcc), DFE completo (ADC/SBB/MUL/CLC/STC/CMC/PTEST/SHLD/SHRD/RCL/RCR/IMUL-1op/SAHF), direct-link site cache | Executa o guest diferente da 0.5.13 provada; flag/liveness errado corrompe comprimento/ponteiro de string (truncagem em 8 = 1 qword) e desvia o fluxo antes do save-read. Suspeita primária. | `W64_JIT_DEEP=1` |
| 2 | **Cache JIT v6/v7** (records compilados pelo lowering deep, appendados sobre a base v5) | Mesmo código suspeito persistido; sem invalidar, desligar o deep não basta. Cache **v8** (`RE2JIT08`): v6/v7 nunca carregam nem migram (só lista de VAs do stale-manifest); v5 provado migra verbatim/AOT v5 carrega; sessão deep usa arquivo `d1` separado. | (automático com `W64_JIT_DEEP=1`) |
| 3 | **NEON copy** (`HP_NEON_COPY`): HLE memcpy/memset/memmove 17..4096 B | Escreve direto em buffers do guest (`w64_jit.c` fast path + `ucrt.c`); caminho de 26 chars cai na janela; ativo e logado na sessão quebrada (44 linhas). Auditoria do código não achou bug óbvio (overlap tratado), mas o mecanismo é direto. | `HP_NEON_COPY=1` |
| 4a | **IO cache / pak LRU** (`HP_IO_CACHE`): blocos .pak de 256 KiB servidos de RAM p/ buffers do guest | Bloco/offset errado = dado do guest corrompido antes do #13 (o guest monta o caminho a partir de dados lidos do pak). | `HP_IO_CACHE=1` |
| 4b | **Dircache** (`HP_DIRCACHE`): stat/listing cacheados (TTL 250 ms) + `ci_resolve`/overlay no host-path | Metadado guest-visível (GetFileAttributes/FindFirst/NtQueryDirectory) e resolução de caminho; `[wave13 dircache] stat hit` logado imediatamente antes do #13 truncado. Não explica a truncagem sozinho, mas pode desviar o guest antes do save-read; custo de manter off é baixo. | `HP_DIRCACHE=1` |

Implementação: `black_screen_suspects_defaults()` em
`android/native/android_main.c` (substitui `safe_mode_defaults()`),
chamada após `env_from_property()`; `setenv(NAME,"0",0)` nunca
sobrescreve valor explícito da property `debug.re7recomp.env`, então o
bisect religa **um** item por vez sem rebuild. JIT-deep/cache v8 já
estavam gateados no JIT (`jit/src/lower.rs`, `arena.rs`, `cache.rs`) e
foram mantidos; só a nomenclatura "safe mode" virou "suspect
isolation" nos comentários. Log novo:
`[tela-preta] only black-screen suspects off by default (jit-deep+cache-v8, neon-copy, dircache, io-cache; all other integration optimizations ON; ...)`.

## Resto LIGADO (e por que cada um sai do conjunto)

Antes desligados pelo safe-mode amplo, agora **ON** de novo:

- **Dynprio** (`HP_DYNPRIO`): só engata após 1800 presents + slow
  sustentado; a truncagem acontece nos primeiros presents. Temporalmente
  impossível como causa.
- **Idle-poll** (`HP_IDLE_POLL`): slices limitados (cap 100 ms,
  broadcast acorda; InitOnce 50 µs→1 ms). Não trava guest, não escreve
  memória do guest.
- **Yield backoff** (`HP_YIELD_BACKOFF`): no máximo 3 pausas limitadas
  e depois `sched_yield` sempre. Idem.
- **Tick CNTVCT** (`HP_TICK_CNTVCT`): monotônico, mesma escala do QPC;
  guest já vivia com QPC/CNTVCT. Não corrompe string.
- **XInput poll cache** (`HP_INPUT_POLL_CACHE`): snapshot invalidado
  por geração/present; input não participa do caminho até o save.
- **Scratch** (`HP_SCRATCH`): buffers TLS host-only p/ conversão
  wide→UTF-8 de caminhos; slots aninhados auditados (pick/release/trim
  só em slot livre, fallback malloc); lê string wide do guest, escreve
  só no host — não produz a truncagem narrow observada.
- **Contain/Memshed** (`HP_CONTAIN`/`HP_MEMSHED`): armados mas **sem
  shed/defer logado** na sessão quebrada; só deferem trabalho nosso
  (cache-save, wakeups de mixer) e liberam pools descartáveis.
- **Frame relief** (`HP_FRAME_RELIEF`): só adia telemetria nossa
  (memreport/[qpc]); guest intocado.
- **Transition cleanup** (`HP_TRANSITION_CLEANUP`): pool host de
  fobj/find com `memset` na reutilização (semântica calloc) e
  destroy/re-init do mutex; race de close já existia com free direto.
- **Aux gates/conc** (`HP_AUX_SPIKE_GATE`/`HP_THERMAL_AUX_GATE`/
  `HP_AUX_CONC`): só threads auxiliares nossas, hold limitado e
  fail-open; guest/present/MF nunca gateados.
- **Lock log fast / log early-out** (`HP_LOCK_LOG_FAST`/
  `HP_LOG_EARLYOUT`): host-only (buffer de log, write O_APPEND, TLS);
  nenhum sink é pulado (`mali_crash_log.txt` preservado). Não toca guest.
- **Lock handle fast** (`HP_LOCK_HANDLE_FAST`): free-list LIFO muda a
  ordem de reuso de handle, mas reuso imediato já existia na 0.5.13
  (scan reusava o menor livre) e double-close agora é guardado. Sem
  mecanismo p/ truncar string.
- **Pools de áudio/MF + MF release** (`HP_AUDIO_POOL`/`HP_MF_FBUF_POOL`/
  `HP_W8_MF_RELEASE`, + lookahead `HP_AUDIO_LOOKAHEAD_BP` e slices
  `HP_LOCK_WASAPI_FAST`/`HP_LOCK_XA_SLICE`, que nunca foram gateados):
  guest nunca chegou a WASAPI/XAudio2/MF na sessão quebrada — não
  rodaram antes do #13.
- **Compile backpressure** (`HP_COMPILE_BACKPRESSURE`): só adia
  compilação especulativa em background após presents; compile sob
  demanda intocado. No máximo aquece mais devagar.

Nunca gateados e confirmados ON (auditados nesta passada):

- **Memcache de save do steam.c** (`rs_cache_read`): **não** é gateado
  por `HP_IO_CACHE` (a API `hp_savecache_*` do io_cache não tem caller;
  quem serve é o cache próprio do steam.c). Fica ON porque só roda em
  FileRead/FileReadAsync, **depois** do #13 — na sessão quebrada nunca
  rodou. (Correção de registro: o safe-mode anterior também não o
  desligava, apesar do comentário dizer "save memcache".)
- **Coalescência de leitura** (`HP_READ_COALESCE`): **não está no
  binário integrado** — só existe no relatório/branch própria; nenhum
  código no tree. Nada a desligar.
- **Spike profiler** (log-only), **prefetch** (hints `fadvise` +
  pacing/batch), **telemetria wave9/10** (ring/cold-expire de trace),
  **layout wave12** (counters/wobj por cache line), **arena THP/
  alinhamento**, **DXVK sampler** (`samplerAnisotropy=2`,
  `samplerLodBias=0.50`, `dxgi.maxSharedMemory=768`): sem mecanismo de
  corrupção guest pré-#13; presents vivos descartam o lado gráfico.
- **Features da fila 0.5.16** (perfis/resumo/etiquetas/zip/volume):
  posteriores ao primeiro sintoma (0.5.15), não podem ser a causa.

## Honestidade / risco

- O culpado **não está isolado num item único**; evidência prova o
  conjunto da regressão, não o item. O conjunto OFF acima é o menor
  defensável por mecanismo+temporalidade. Se a imagem voltar, o bisect
  (religar um por vez) identifica o culpado com o jogo jogável no meio;
  se **não** voltar, a causa está fora das 4 suspeitas e o próximo log
  decide — candidatos restantes: perfis de save/sync, prefetch save
  `files=0` (vs `files=2` na boa, ainda sem explicação), profiler,
  overlay do launcher, ou interação entre itens ON.
- Risco de religar o resto: se o culpado for um item ON (ex.: scratch
  ou handle-fast por caminho não previsto), a tela continua preta e o
  log novo (com `[tela-preta]` e caminho do #13) separa isso do
  conjunto OFF. Nenhum item ON escreve memória do guest nem executa o
  guest diferente da 0.5.13, exceto via HLE já existente.
- FPS: com NEON/io-cache/dircache off e lowering 0.5.13, parte do
  ganho da integração fica de fora até o bisect religar inocentes;
  nenhum ganho prometido — só o teste no celular prova.
- Regras absolutas respeitadas: nenhum toque em
  ResizeBuffers/swapchain/resolução/SurfaceView/`re7.exe`; VRAM 1800,
  `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF, MP4 via
  AMediaCodec e `mali_crash_log.txt` preservados.

## Testes locais (esta passada)

- `cargo test` em `jit/`: **40 passed, 0 failed** (default, deep off) e
  **40 passed, 0 failed** com `W64_JIT_DEEP=1`.
- Harness host de `black_screen_suspects_defaults()` extraída do
  `android_main.c` (`gcc -Wall -Wextra -Werror`): override explícito
  `HP_NEON_COPY=1` preservado; `HP_DIRCACHE=0`/`HP_IO_CACHE=0`
  aplicados; `HP_DYNPRIO`/`HP_SCRATCH`/`HP_LOCK_LOG_FAST`/
  `HP_AUDIO_POOL`/`HP_COMPILE_BACKPRESSURE`/`HP_CONTAIN` intocados — OK.
- `git diff --check`: limpo. `python3 tools/audit_clean_tree.py`:
  **AUDIT PASS (206 files clean)**.
- **Sem SDK Android local**: nenhum compile Android feito nem fingido;
  prova de build é CI após o "sobe" do Eai + bump 0.5.17/58.

## Teste essencial no celular (um só)

Instalar a próxima build (0.5.17/58, após bump autorizado) e abrir até
o menu. No log, nesta ordem:

1. `[tela-preta] only black-screen suspects off by default ...`
2. `[jit] jit-deep codegen off ...` + `[jit] direct-link site cache off`
3. Cache **v8** (migração do v5 ou load v8; v6/v7 só stale, não
   carregados).
4. `RemoteStorage #13(./win64_save/data00-128.bin)` **completo**,
   seguido de `#15`/FileRead, WASAPI/XAudio2 e MF/menu (sequência boa).
5. Imagem do jogo (não só HUD/controles), com o resto das otimizações
   ligadas (dynprio/contain/etc. logando como antes).

Se continuar preto: exportar log/zip **com a tela preta ainda aberta**
(não sair antes). Se voltar: bisect religando **um** suspeito por vez
via `debug.re7recomp.env` (`HP_NEON_COPY=1`, depois `HP_IO_CACHE=1`,
`HP_DIRCACHE=1`, por último `W64_JIT_DEEP=1`) até o sintoma voltar —
esse é o culpado e só ele fica desligado.
