# NEW_OPT_REPORT — itens 4, 6 e 7 (backpressure / coalescência de leitura / contenção de lock)

Worktree: `~/workspace/re7-new-tbdr-opt`, branch nova `exp/new-tbdr-sync-io-opt`,
base `d0bca4c` (0.5.13-exp/code 54). Trabalho **local apenas**: sem push, sem
build/CI, sem upload. Mudanças não commitadas na worktree. Outras worktrees não
foram tocadas (a árvore suja de `re7-work-049` continua com os mesmos 7 arquivos).

**Ganho de FPS: NÃO provado.** Nada aqui foi medido no aparelho. O que está
provado é comportamento/correção offline (testes abaixo) e redução estrutural
de trabalho/contenção. FPS só o teste do Eai no celular decide.

**Bump de versão obrigatório antes de qualquer build:** a versão continua
`0.5.13-exp` / code 54 (igual às outras branches experimentais). Antes de subir
qualquer build desta branch, bumpar `versionName`/`versionCode` para um valor
novo e único — nunca reutilizar 0.5.13/54 (já existem dois builds diferentes
com esse nome).

## Investigação (evidência no código da base d0bca4c)

### Item 4 — o que compila em background
- `jit/src/precompile.rs`: dois modos especulativos em little cores nice=10 —
  manifest (cache stale, tetos 240 s ativos/120 CPU-s/24.576 funções/600 s de
  janela) e full `.pdata` sweep opt-in (`W64_JIT_PRECOMPILE_ALL=1`, dezenas de
  minutos). Compilação fora do `compile_lock`, publish em batches ≤128 KiB.
- Duty-cycle existente: manifest estaciona a ≥25 fps sustentado e roda half
  duty quando presents "engatinham" (<15 fps, pensado como loading); **full
  sweep roda half duty durante todo o gameplay**, sem olhar fps. Ou seja: na
  área pesada a 8–13 fps o sweep continua consumindo ~1 little-core
  equivalente + publish/cache-append, competindo por banda de memória/térmica.
- Sinal de fase já existe e é barato: `w64_jit_precompile_note(presents,
  paused)` a cada ~2 s (`android/native/android_main.c` cache-save thread) →
  `fps_x10` em `precompile::note`. Nenhuma medição nova no caminho quente.
- JIT sob demanda (`find_or_compile` em `jit/src/lib.rs`) é bloqueante — o jogo
  espera a função. **Não é adiável e não foi tocado.**

### Item 6 — caminho real de leitura
- `KERNEL32!ReadFile` em `runtime/src/k32_file.c`: `read()`/`pread()` direto no
  fd, sem nenhuma janela/cache (o LRU `.pak` é de outra branch, não está aqui
  e não foi recriado). Não existe `NtReadFile` nesta base.
- UCRT `fread` (`runtime/src/ucrt.c`) já é bufferizado pela libc; `MapViewOfFile`
  é `mmap` (readahead do kernel). Nenhum dos dois foi tocado — coalescência
  neles seria duplicar buffer existente.
- Não há evidência em log do tamanho típico das leituras do jogo nesta base;
  a telemetria nova (`small/hits/fills/bypass_large`) é justamente para medir
  isso no aparelho antes de afirmar qualquer ganho.

### Item 7 — locks compartilhados com main/workers (inventário)
Pesados dentro da seção crítica, encontrados por grep + leitura:
- `g_log_mu` (`runtime/src/core.c`): `w64_log` segurava o mutex durante
  `__android_log_write` + 3× `fputs(stderr)` + `fflush` do arquivo de log em
  storage FUSE. Chamadores incluem a thread de Present (`[stutter]`/`[spike]`
  em `gfx/hp_d3d11.cpp`), áudio e workers — um flush lento travava todos.
- `g_h_mu` (`runtime/src/core.c`): `w64_handle_new` fazia scan linear de
  `g_handles[65536]` a partir do slot 16 **sob o mutex**, em toda alocação de
  handle (arquivo/evento/thread, main + workers). Hold crescia com handles vivos.
- `g_xamu` (`runtime/src/xaudio2.c`): mixer segurava o mutex durante o mix
  inteiro de 256 frames × até 128 vozes; `SubmitSourceBuffer/Start/Stop/
  GetState` do guest esperavam atrás.
- `cl->mu` (`runtime/src/wasapi.c`): `ReleaseBuffer` copiava frame a frame
  (módulo por frame) e o pump convertia um período inteiro, ambos sob o mutex
  contra a thread de refill do FMOD.
- `g_view_mu` (`runtime/src/k32_file.c`): `munmap` de view grande sob o mutex.
- `g_qmu` (`runtime/src/user32.c`): `w64_log` dentro do mutex da fila de
  mensagens (uma vez, fila cheia) contra `PeekMessage/GetMessage` da main.
Investigados e **não** alterados (seção já curta ou risco > ganho):
`compile_lock` do JIT (publish ≤128 KiB já medido via `publish_max_ms`/
`demand_lock_wait_*`), `g_kmu` de `native_call.c` (só primeira chamada, L1
lock-free na frente), `g_arena_mu` (scan de free-list do arena — tamanho real
desconhecido sem log), locks de steam/user32-queue/k32_sync (scans pequenos ou
já com spin-backoff + telemetria `[sys] spin`), `checkpoint_lock` do precompile
(só workers), `g_audio_mu`/`g_pad_mu` do android_main (open uma vez / snapshot
curto; rumble já solta antes do JNI).

## O que mudou por item

### 4. Backpressure de compilação em background — `jit/src/precompile.rs` (+424/−15)
Máquina de estados pura (`BpMachine`, testável) alimentada pelo sinal de fase
existente; worker 0 avança a máquina a cada iteração do loop externo
(8–250 ms, fora do caminho do frame), os demais leem o modo atômico publicado.
- **Engata** quando fps < 20 sustentado por 4 s **e** presents ≥ 1800 (antes
  disso é menu/loading, onde presents engatinhando é exatamente a janela que o
  precompile deve aproveitar). Pausado/wait-hold/pré-present nunca engata.
- **Pausa** todos os workers por no máximo **12 s** (teto de adiamento), depois
  **drip**: worker 0 a quarter-duty (slice 8 ms / sleep 24 ms) por 4 s —
  progresso mínimo garantido — repetindo enquanto o frame estiver lento.
- **Libera** com fps ≥ 23 sustentado 2 s (histerese 20–23: nem engata nem
  libera), ou imediatamente ao entrar em estado bloqueado (pausa/wait-hold).
- Ao parquear, o worker faz flush do batch e **desclaima o chunk em voo +
  checkpoint**; ao retomar, re-claima e regrava o checkpoint antes de compilar.
  Sem isso, morrer durante a pausa de 12 s pularia o resto do chunk claimed na
  próxima sessão (proteção anti-poison viraria perda). Com isso, a janela de
  perda é a mesma de antes.
- Kill-switch: **`HP_COMPILE_BACKPRESSURE=0`** restaura o duty-cycle antigo
  exatamente (a máquina nunca engata). Default: ligado.
- Telemetria (transições são rate-limited por construção, ≥2 s entre linhas):
  ```
  [jit-pre] start mode=all_pdata ... duty=little_half_gameplay_quarter_background backpressure=on(HP_COMPILE_BACKPRESSURE)
  [backpressure] state=pause reason=slow_frame fps=11.5 presents=54321 pauses=1 drips=0 releases=0 paused_total_ms=0 deferred_slices=0
  [backpressure] state=drip reason=deferral_ceiling fps=12.0 presents=54465 pauses=1 drips=1 releases=0 paused_total_ms=12000 deferred_slices=96
  [backpressure] state=off reason=fps_recovered fps=27.5 presents=55900 pauses=2 drips=1 releases=1 paused_total_ms=24000 deferred_slices=192
  ```
  E campos `bp_pauses= bp_drips= bp_releases= bp_paused_ms= bp_deferred=`
  anexados às linhas `[jit-pre] progress/end` existentes.

### 6. Coalescência de leituras pequenas — `runtime/src/k32_file.c` (+328/−22)
Janela de read-ahead por handle em `ReadFile_` (não é cache/LRU):
- **Elegibilidade** (decidida no open): arquivo regular, aberto **somente
  leitura** (inclui fallback RDWR→RDONLY por EACCES) e **≥4 MiB** — o formato
  `.pak`. Saves/configs (graváveis ou pequenos) ficam no caminho antigo.
- Leitura pequena = **≤64 KiB**. Janela default **256 KiB**
  (`HP_READ_COALESCE_KB=64..1024`), preenchida com um `pread` em loop
  (curto só em EOF/erro parcial); leituras seguintes dentro da janela são
  servidas por `memcpy`, sem chamada ao storage. Leitura que cruza o fim da
  janela sem EOF conhecido refaz a janela no offset pedido (nunca devolve
  short-read espúrio); cruzando EOF conhecido devolve o short-read correto.
- **Orçamento**: 1 janela/handle, máx. **32 janelas** no processo (reserva
  atômica via CAS; ≤8 MiB no tamanho default), liberada no close.
- **Invalidação**: write/truncate pelo mesmo handle invalida; mapping gravável
  (`PAGE_READWRITE/WRITECOPY/EXECUTE_*`) invalida **e desliga** a coalescência
  do handle para sempre; close libera; seek não invalida (janela é chaveada por
  offset — seek para dentro é hit, para fora é refill); janela **expira em
  5 s**, limitando quanto tempo uma escrita por *outro* handle pode ficar
  invisível. Leitura grande (>64 KiB) bypassa sem invalidar.
- **Posição sequencial** rastreada no fobj (`pos/pos_dirty`), sincronizada de
  volta ao fd antes de qualquer operação direta; `SetFilePointer SEEK_CUR` usa
  a posição rastreada; overlapped não move posição (como antes).
- **Thread-safety**: mutex por handle. Sequencial segura o mutex durante o
  fill (posição compartilhada é serial por natureza); **overlapped preenche
  fora do mutex** (buffer temporário, instala sob o mutex) para não serializar
  streaming paralelo no mesmo handle atrás do FUSE.
- Kill-switch: **`HP_READ_COALESCE=0`** restaura o caminho `read/pread` antigo
  exatamente. Default: ligado.
- Telemetria rate-limited (30 s), fora de qualquer lock de handle:
  ```
  [io-coalesce] small=15234 hits=11002 fills=4231 hit_bytes=45219840 fill_bytes=1083174912 bypass_large=812 windows=3 window_kb=256
  ```
  `hits` = chamadas ao storage evitadas; `fill_bytes` vs `hit_bytes` mostra o
  desperdício de read-ahead (se `fill_bytes >> hit_bytes`, a janela está grande
  demais ou as leituras são esparsas — aí `HP_READ_COALESCE_KB=64` ou desligar).

### 7. Contenção de lock — `core.c` (+165/−21), `xaudio2.c` (+48/−6), `wasapi.c` (+73/−13), `k32_file.c` (view), `user32.c` (+5/−1)
Cada mudança com kill-switch próprio restaurando o comportamento antigo:
- **Log sem mutex** (`HP_LOCK_LOG_FAST=0` = mutex+stdio antigo): linha inteira
  (timestamp+mensagem+\n) composta em buffer de pilha e emitida com **um
  `write()` por sink**, sem segurar lock. Fd do log é `O_APPEND` (append de um
  write é atômico, linhas não intercalam); logcat já é atômico por chamada.
  Durabilidade igual à antiga (linha chega ao arquivo antes do retorno, como
  no `fflush`). Mutex só no setup único do fd e no caminho do kill-switch.
- **Free-list de handles** (`HP_LOCK_HANDLE_FAST=0` = scan linear antigo):
  alocação O(1) sob o mesmo `g_h_mu`; close só devolve slot que estava
  alocado (double-close não entrega o mesmo slot duas vezes). Semântica de
  reuso igual em espécie (antes: menor slot livre; agora: mais recente).
- **Mixer XAudio2 em fatias** (`HP_LOCK_XA_SLICE=0` = hold único antigo; outro
  valor = frames/fatia, clamp 16..256, default 64): solta e readquire `g_xamu`
  a cada fatia com `sched_yield` entre elas. Estado da voz é consistente na
  fronteira da fatia e revalidado por fatia (destroy/flush/submit entre fatias
  = entre quanta). Linha de start e log de 10 s ganham `slice`/`mix_hold_max_us`.
- **WASAPI spans/snapshot** (`HP_LOCK_WASAPI_FAST=0` = loops por frame antigos):
  `ReleaseBuffer` copia em ≤2 spans do ring; pump copia o período cru em ≤2
  spans sob o mutex e converte fora dele. Índices/fill/played/cadência do
  evento/sink inalterados.
- **`munmap` fora do `g_view_mu`** (`HP_LOCK_VIEW_FAST=0` = antigo): remove da
  tabela sob o lock, desmapeia depois de soltar.
- **`w64_log` fora do `g_qmu`** (sem kill-switch: semântica idêntica, o aviso
  único de fila cheia só muda para depois do unlock — documentado no código).
- Telemetria: campo na linha `[sys]` existente (sem medição cara por aquisição;
  contadores atômicos relaxados + scan-max):
  ```
  [sys] rss=... | spin cs=... | lock log=12345/678KB hnew=54321 hscan_max=1 | cpu_mhz=... | temp=...
  [xaudio2] last 10.0s: ... mix_hold_max_us 87 mix_slices 749
  ```
  `hscan_max` é o proxy direto do hold antigo: no harness offline, 5000
  handles vivos deram `hscan_max=5000` no caminho antigo e `1` no novo.

### Flags de ambiente (todas default ligado; `=0` restaura o comportamento antigo)
| Flag | Default | Efeito do `=0` |
|---|---|---|
| `HP_COMPILE_BACKPRESSURE` | on | duty-cycle de precompile antigo |
| `HP_READ_COALESCE` | on | `ReadFile` = `read/pread` direto antigo |
| `HP_READ_COALESCE_KB` | 256 (64..1024) | tamanho da janela |
| `HP_LOCK_LOG_FAST` | on | `w64_log` com mutex + stdio + fflush |
| `HP_LOCK_HANDLE_FAST` | on | scan linear de handles sob mutex |
| `HP_LOCK_XA_SLICE` | 64 | hold único do mixer (outro valor = fatia) |
| `HP_LOCK_WASAPI_FAST` | on | loops por frame sob `cl->mu` |
| `HP_LOCK_VIEW_FAST` | on | `munmap` sob `g_view_mu` |

## Testes rodados (offline, neste ambiente)
- **Rust**: `cargo test --offline --lib` em `jit/` — **31 passed** (26 antigos
  + 5 novos da máquina de backpressure: engate só após sustentado, histerese,
  pausa limitada por drip com `paused_ms` exato, estado bloqueado nunca engata
  e libera, reset de relógio em re-init não trava). Target fora da worktree.
- **`tools/test_io_coalesce.c`** (novo): inclui o `k32_file.c` real com stubs e
  dirige CreateFileA/ReadFile/WriteFile/SetFilePointer/CloseHandle reais sobre
  arquivo padronizado de ~5 MiB, com ASan+UBSan. Cobre: fill+7 hits sequenciais,
  `SEEK_CUR` = posição rastreada, seek dentro/fora da janela, leitura grande
  bypass mantendo posição, overlapped sem mover posição, short-read em EOF,
  erro 38 overlapped em EOF, sequencial em EOF = 0 bytes sucesso, write em
  handle read-only falha + invalida (refill), close zera janelas.
  Resultado: `OK (enabled=1 small=17 hits=9 fills=8 bypass_large=1)` e com
  `HP_READ_COALESCE=0`: `OK (enabled=0 small=0 hits=0 fills=0)` — mesmos dados.
- **`tools/test_lock_core.c`** (novo): inclui o `core.c` real com stubs, ASan+UBSan.
  5000 handles distintos, fecha metade com double-close, realoca sem duplicar
  slot nem reusar slot vivo; 8 threads × 500 linhas de log sem intercalar
  (4000 linhas íntegras no arquivo). Fast: `hscan_max=1`; kill-switches:
  `hscan_max=5000`, log íntegro também. Ambos `OK`.
- **Syntax-check**: `gcc -fsyntax-only` em todos os `runtime/src/*.c` — todos
  OK exceto `vorbis.c`, que falha por `third_party/stb/stb_vorbis.c` ausente
  nesta worktree limpa (pré-existente, sem relação com estas mudanças).
- **Audit**: `python3 tools/audit_clean_tree.py` → `AUDIT PASS (147 files clean)`.
- **Não verificado localmente** (só CI/aparelho prova): build Android/Gradle/NDK
  completo (sem NDK neste ambiente), link do `.so`, comportamento em bionic
  (mutex/write/O_APPEND são POSIX padrão, mas não executado), e qualquer efeito
  em FPS/áudio no aparelho. Os harnesses rodam em glibc x86-64.

## Riscos e ressalvas
- **Backpressure × loading longo**: presents ≥1800 é proxy de "já entrou no
  jogo". Um loading longo a <20 fps depois disso adia o precompile (drip
  garante ~1/16 do ritmo half-duty de 2 threads durante o ciclo). No modo
  manifest a janela de parede de 600 s continua correndo durante a pausa —
  pode expirar com menos funções pré-compiladas, trocando por frames menos
  disputados. Se o log mostrar `state=pause` durante loading, subir
  `BP_MIN_PRESENTS` é o ajuste.
- **Backpressure × sweep mais lento**: full sweep termina mais tarde em área
  pesada contínua (é o ponto), mas funções não pré-compiladas caem no JIT sob
  demanda quando o jogo as pede. Observar `demand_compiled`/`demand_lock_wait_*`
  nas linhas `[jit-pre]` junto dos `bp_*`.
- **Coalescência × escrita por outro handle**: janela pode servir dado de até
  5 s atrás se outro handle/processo escrever o mesmo arquivo grande read-only.
  Elegibilidade (≥4 MiB + read-only) torna isso improvável para `.pak`, mas não
  impossível em teoria. Kill-switch existe.
- **Coalescência × read-ahead desperdiçado**: leituras esparsas de 4 KiB em
  offsets distantes pagam fill de 256 KiB cada — pior que antes em banda.
  `fill_bytes` vs `hit_bytes` no log decide; `HP_READ_COALESCE_KB=64` reduz.
- **Posição rastreada**: só handles elegíveis; todo caminho que move posição
  (read/write/seek/truncate/mapping) foi auditado em `k32_file.c`. Não existe
  `DuplicateHandle` nesta base (grep), então não há segundo fobj para o mesmo
  fd. `CreateFileMapping`+`MapViewOfFile` não movem posição do fd.
- **Log sem mutex × stderr compartilhado**: `eprintln!` do Rust e outros
  `fprintf(stderr)` já não estavam sob `g_log_mu`; um único `write()` por linha
  intercala menos que os 3 `fputs` antigos, nunca mais.
- **Free-list × reuso de slot**: reuso imediato já existia (menor slot); agora é
  o mais recente. Handle stale guardado pelo guest pode colidir com objeto novo
  nos dois esquemas — sem mudança de classe de risco.
- **Fatias do mixer × submit no meio do quantum**: buffer submetido entre
  fatias pode tocar ainda neste quantum (antes: no próximo). Audivelmente
  neutro/menos latência; callbacks de fim de buffer continuam validados por
  liveness antes de disparar, como antes.
- **WASAPI snapshot**: formato é fixo desde o `Initialize` (pump nasce depois);
  volume é snapshot no início do período (antes: lido durante a conversão sob
  lock — diferença de no máximo um período em mudança de volume).

## O que observar no aparelho (runtime.log)
1. `[backpressure] state=pause` só em gameplay pesado (não em loading/menu);
   fps nas linhas `[stutter]`/`[dxgi]` durante pause vs drip; `bp_paused_ms`
   crescendo e `processed` do `[jit-pre]` avançando nos drips.
2. `[io-coalesce]`: `hits/small` alto = coalescência pegando o padrão real;
   `fill_bytes/hit_bytes` perto de 1 = janela bem dimensionada; `small=0` com
   `bypass_large` alto = jogo lê grande e o item 6 é neutro (não inventar ganho).
3. `[sys] lock ... hscan_max=1` e `[xaudio2] mix_hold_max_us` menor que no
   build anterior (comparar com `HP_LOCK_XA_SLICE=0` se quiser A/B).
4. Áudio sem underrun novo (`[xaudio2] underruns`, `[wasapi] blocks short`),
   save/load normal, nenhum crash novo em `mali_crash_log.txt`.
5. A/B honesto: cada flag `=0` restaura o comportamento antigo daquela peça —
   dá para isolar qual item ajuda/atrapalha sem rebuild, via env do launcher.

## O que NÃO foi feito e por quê
- **Itens 1, 2, 3, 5** (store/resolve, barriers, constant buffers, clamp LOD):
  fora do escopo autorizado ("Faça só esses" = 4, 6, 7); DXVK já trata parte
  disso internamente. Nada foi implementado deles.
- JIT sob demanda não é adiado nunca (bloqueante, jogo esperando).
- LRU `.pak` da branch `exp/io-lru-cache-fuse` não foi recriado nem tocado;
  profiler de spikes idem. Dedup de binds não implementado.
- Nenhum lock-free complexo novo: só free-list sob o mesmo mutex, snapshot-e-
  soltar, spans, fatias e write único — correção acima de micro-otimização.
- Sem bump de versão (ver topo), sem push, sem CI, sem commit.

## Regras absolutas — confirmação
- ResizeBuffers/CreateSwapChain/resolução interna/SurfaceView/buffer count:
  **não tocados** (nenhum arquivo de gfx/swapchain no diff).
- `re7.exe`: não tocado nem presente na worktree.
- Teto VRAM 1800 MiB, `dxvk.gplAsyncCache=False`, `dxvk.minSwapchainLatency=False`,
  ADPF, caminho MP4/AMediaCodec, `mali_crash_log.txt`: nenhum arquivo de config
  DXVK/launcher/áudio-sink/MP4 no diff; preservados. (O `1800` que aparece no
  diff é `BP_MIN_PRESENTS`, presents — sem relação com VRAM.)
- Clean-room: `tools/audit_clean_tree.py` → **AUDIT PASS**; nada de
  build/work/out/third_party/ref/gen/exe/dll/pak/so/apk/keystore/IP staged ou
  presente; arquivos novos são só os dois harnesses em `tools/` e este relatório.
- Versão continua 0.5.13-exp/54; **bump obrigatório antes de qualquer build**.

## Arquivos alterados
```
jit/src/precompile.rs   +424/-15   item 4 (+5 testes unitários)
runtime/src/k32_file.c  +328/-22   item 6 + munmap fora do lock (item 7)
runtime/src/core.c      +165/-21   item 7 (log + handles + telemetria [sys])
runtime/src/wasapi.c     +73/-13   item 7
runtime/src/xaudio2.c    +48/-6    item 7
runtime/src/user32.c      +5/-1    item 7
tools/test_io_coalesce.c  novo (230 linhas)  harness item 6
tools/test_lock_core.c    novo (143 linhas)  harness item 7
NEW_OPT_REPORT.md         novo (este relatório)
```
