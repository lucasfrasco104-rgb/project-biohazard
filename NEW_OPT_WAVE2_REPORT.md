# NEW_OPT_WAVE2_REPORT — itens 6, 7 e 8 (prioridade dinâmica / aquecimento de pipelines / polling ocioso)

Worktree: `~/workspace/re7-wave2`, branch nova `exp/new-opt-wave2`, base
`d0bca4c` (0.5.13-exp/code 54, mesma base das branches irmãs). Trabalho
**local apenas**: sem push, sem build/CI, sem upload, sem commit. O clone
sujo da 0.5.14 (`re7-work-049`) e as worktrees irmãs não foram editados.

**Ganho de FPS: NÃO provado.** Nada foi medido no aparelho. Provado
offline: lógica de decisão (harness), sintaxe e audit. FPS só o teste do
Eai no celular decide — inclusive a possibilidade de o item 6 *piorar*
(ver riscos).

**Bump de versão obrigatório antes de qualquer build:** a versão continua
`0.5.13-exp` / code 54. Antes de subir qualquer build desta branch,
bumpar `versionName`/`versionCode` para valor novo e único — nunca
reutilizar 0.5.13/54 (já existem dois builds diferentes com esse nome).

## Resumo por item

| Item | Resultado |
|---|---|
| 6. Prioridade dinâmica de workers | **Implementado** (`HP_DYNPRIO`, default ligado) |
| 7. Aquecimento de pipelines/shaders pós-load | **Inviável sem inventar** — documentado com evidência abaixo, nada fingido |
| 8. Redução de polling/timers ociosos | **Implementado** (`HP_IDLE_POLL`, default ligado) |
| 1–5 (escala dinâmica, frustum, ordenação, staging, overdraw) | Fora, documentado abaixo |

## Correção pós-revisão — 2 bloqueantes (2026-12-16)

Revisor reprovou a primeira versão; os dois bloqueantes foram corrigidos
localmente (sem commit/push/build), só em `k32_sync.c` e `user32.c`:

1. **Race de `setpriority` fora do mutex (item 6).** Antes,
   `dynp_register`/`dynp_set_base` calculavam o nice sob `g_dynp_mu`,
   mas o chamador aplicava `setpriority` depois de soltar o lock (e
   `w64_dynprio_protect_self` idem). Interleaving fatal: worker nasce
   durante demotion (applied calculado +5), transição de restore roda
   no meio (seta nice 0, registra `applied_nice=0`), e o `setpriority
   (+5)` atrasado do spawn deixava o worker **preso demoted para
   sempre**, com o registry achando que estava restaurado (transições
   seguintes pulam `want == applied`). Correção: invariante documentada
   no código — **todo** `setpriority` em worker guest (spawn register,
   `SetThreadPriority`, restore do protect-self e transições
   demote/restore) roda sob `g_dynp_mu`, com compute+apply+record
   atômicos (`dynp_register_and_apply`, `dynp_set_base_and_apply`,
   `dynp_apply_locked`). `applied_nice` só muda em sucesso; falha deixa
   o valor antigo/`DYNP_APPLIED_UNKNOWN` (slot novo) para a próxima
   transição tentar de novo em vez de pular; `ESRCH` desativa a entrada
   (sem aplicar em tid reciclado). Workers untracked (registry cheio/
   ainda não registrados) também aplicam sob o mesmo lock.
   `HP_DYNPRIO=0` continua sendo o `setpriority` direto antigo.
2. **Lost wakeup de `WM_TIMER` no MsgWait sem handles + data race em
   `g_timers` (item 8).** Antes, o slice era calculado **antes** de
   pegar `g_qmu` e `g_timers` era lido/escrito sem lock
   (`next_timer_due_in_ms`, `pump_ui_if_owner`, `SetTimer`, `KillTimer`
   em threads guest quaisquer). Um `SetTimer` concorrente podia mutar o
   timer e dar broadcast entre o cálculo do slice e o `cond_wait` —
   broadcast perdido, waiter dormindo no slice velho (até o heartbeat
   de 100 ms) além do due do `WM_TIMER` novo. Correção: `g_timers` é
   guardado por `g_qmu` em **todos** os acessos (pump coleta os timers
   vencidos e avança `next_ns` sob lock e posta depois de soltar, pois
   `q_post` pega `g_qmu`; `SetTimer`/`KillTimer` mutam e dão broadcast
   sob lock); no MsgWait sem handles, checagem de fila + cálculo do
   slice (`idle_wait_slice_ms_locked`) + `cond_wait` acontecem sob o
   mesmo lock — ou a mutação do timer entrou antes do cálculo (e está
   refletida no slice) ou o broadcast entra depois que o `cond_wait`
   solta o lock atomicamente (e acorda o waiter para recalcular). Sem
   janela para wakeup perdido e sem data race na tabela de timers.
   `GetMessage` já calculava o slice sob lock; agora lê `g_timers`
   também sob lock via a versão `_locked`.

Testes re-rodados após a correção: harness `tools/test_wave2.c` com
ASan+UBSan → `OK wave2 logic (dynprio + idle-poll)`; syntax-check
`-Wall -Wextra` de `k32_sync.c`/`user32.c` limpo (só warning
pré-existente de `cpu64.h`); syntax-check de todos `runtime/src/*.c`
só falha `vorbis.c` (pré-existente, `third_party/stb` ausente);
`tools/audit_clean_tree.py` → `AUDIT PASS (148 files clean)`;
`git diff --check` limpo. As correções são de sincronização e não
mudam a lógica pura do harness; concorrência real e FPS continuam só
prováveis no aparelho/CI — **ganho de FPS não provado**.

## Investigação (evidência no código da base d0bca4c)

### Item 6 — quem compete com main/submit hoje
- Guest workers (`CreateThread` → `thread_main`, `runtime/src/k32_sync.c`)
  rodam em **nice 0** salvo se o jogo chamar `SetThreadPriority`
  (`win_prio_to_nice`: time-critical −16, highest −10, above −6, normal 0,
  below 4, idle 10). Ou seja: job workers NORMAL têm o **mesmo peso CFS**
  que game-main/present-submit, que só recebem affinity preferencial de
  big cores (`w64_thread_affinity_pref`, já existente — não recriada).
- Já rebaixados/protegidos fora do alcance: precompile JIT nice 10 em
  little cores, prefetch nice 10, mixer XAudio2 nice −16, dispatcher de
  waitable timers nice −12. Threads internas da DXVK (compiler/submit)
  vivem no plugin e não são guest threads.
- Sinal de fase barato já existe: `cache_save_thread`
  (`android/native/android_main.c`) alimenta presents+paused a cada ~2 s
  ao duty-cycle do precompile. O item 6 usa **o mesmo feed** — nenhuma
  thread/timer de polling novo (sinergia com o item 8).

### Item 7 — por que não há mecanismo reaproveitável
Evidência, não opinião:
1. **A fonte da DXVK não está no repo.** `gfx/dxvk_269/` e `gfx/dxvk_1103/`
   contêm só `CMakeLists.txt`; `gfx/dxvk/prepare_269.py` recebe a fonte
   externa (`third_party/dxvk-gplall`, ausente na worktree limpa) e a
   copia/patcha em build-time. Pipeline/shader compile é interno ao
   plugin `.so`.
2. **A API do plugin não expõe warmup.** `gfx/hp_dxvk_api.h`
   (`hp_dxvk_backend_t`) tem apenas: bind, WSI (janela/tela/pause),
   `save_pipeline_cache`, `present_count`, classify/trace/present,
   create device/factory. Não há enumerar pipelines/shaders, não há
   "compilar estes pipelines agora", não há callback de área/load.
3. **O runtime não captura shaders.** `gfx/hp_d3d11.cpp` classifica
   vtable calls (Draw/DrawIndexed/PSSetShader etc. viram `NK_REG4`
   genérico); não há interceptação de `CreateVertexShader`/
   `CreatePixelShader` nem bytecode guardado para reemitir depois.
   Inventar captura+replay de estado D3D11 seria um subsistema novo com
   risco de imagem — exatamente o que o escopo proíbe fingir.
4. **Não há sinal de mudança de área/load.** Só presents+paused. Inferir
   "trocou de área" de stall de presents é chute; e mesmo com o sinal,
   sem a lista de pipelines da área nova não há o que aquecer.
5. **O que já existe e já cobre o reaproveitável:** pipeline cache da
   DXVK (`vk_pipeline.cache`/`.dxvk-cache`, save em 60/360/660 s e a cada
   300 s + background/exit), `prefetch.c` com `fadvise(WILLNEED)` nos
   caches/Mesa shader cache no boot, `dxvk.enableAsync=True` +
   `numCompilerThreads` (default 2, launcher 2|4 via
   `HP_DXVK_ASYNC_THREADS`), e telemetria de compile já no log
   (`[stutter]`/`[spike]` com `gp=`/`cp=` ms). Reemitir `fadvise` nos
   arquivos de cache após um stall **não compila pipeline nenhum** (o
   cache já foi lido na criação do device) — seria teatro, não foi feito.
6. `dxvk.gplAsyncCache=False` no Mali é regra do Eai e foi preservada;
   religar GPL async cache como "warmup" violaria a regra e o histórico
   (cache ~7 MB pesando no PanVK).

**O que destravaria o item 7 de verdade** (decisão futura, fora desta
wave): patch no `prepare_269.py` expondo no plugin uma API nova —
enumerar o state cache e compilar pipelines em background com orçamento
de tempo/threads — ou captura de `Create*Shader`+estado no
`hp_d3d11.cpp` com replay controlado. Ambos mexem na DXVK interna/
imagem e precisam de autorização e teste próprios.

### Item 8 — inventário de polling
Encontrados (grep `usleep/sleep` + leitura), classificados:
- **Corrigidos:** `MsgWaitForMultipleObjects[Ex]` sem handles: poll de
  2 ms (500 wakeups/s) numa fila vazia, embora `q_post`/`PostQuit` já
  fizessem broadcast em `g_qcv`. `GetMessage` na UI thread: slice fixo
  de 5 ms (200 wakeups/s) idem. `MsgWait` com handles: slice fixo de
  2 ms só para re-checar a fila (o `w64_wait_objs` já acorda no sinal
  via futex/condvar). `InitOnce*`: poll do atomic a cada 50 µs
  (20 mil wakeups/s por waiter) enquanto outro thread inicializa.
  `cache_save_thread`: `snprintf`+`unlink()` do marker
  `.system_boot_incomplete` em storage FUSE **a cada 2 s para sempre**,
  mesmo depois de apagado. `memreport` (só com `W64_MEMMAP`): 2×
  `getenv` + `access()` por segundo para sempre.
- **Investigados e não alterados** (risco > ganho ou semântica do guest):
  mixer XAudio2 `usleep(2000)` com fila cheia (dormir proporcional ao
  excesso atrasaria os callbacks `OnProcessingPassStart` que alimentam
  o Wwise — risco de underrun); pump WASAPI 10 ms (cadência do evento
  que o cliente usa para refill); profiler 250 Hz (só `W64_PROF=1`,
  diagnóstico — mudar altera a medição); `rwait` 100 ms, timers de
  threadpool/timer-queue (semântica pedida pelo guest); QPC pausado
  2 ms (throttle intencional em background); PadView `fpsTicker`
  500 ms (só com overlay/drawer aberto, é redraw de UI); feed de 2 s do
  `cache_save_thread` (frescura do sinal de fase é requisito documentado
  no código — um evento de foreground perdido estacionaria o sweep).

## O que mudou por item

### 6. Prioridade dinâmica — `runtime/src/hp_wave2.h` (novo, lógica pura) + `k32_sync.c` + feed
Máquina de estados pura (`hp_dynp_note`, testável offline) + registry de
workers guest em `k32_sync.c` (ktid, base nice, applied nice; máx. 256,
excedente fica sem tracking com log único):
- **Engata** com fps < 20 sustentado por ≥3 s **e** presents ≥ 1800
  (antes disso é menu/loading — rebaixar quem está carregando só atrasa
  o load). Pausado nunca engata; pausar restaura na hora (feed de
  lifecycle além do feed de 2 s).
- **Rebaixa** só workers com base nice ≥ 0 (NORMAL/below/idle) em
  `HP_DYNPRIO_DELTA` (default **+5**, clamp 1..8), teto **nice 12**
  (~1/8 do peso do nice 0 — nunca perto de starvation de CFS).
- **Nunca rebaixa:** base nice < 0 (o jogo pediu above/highest/
  time-critical — áudio/render), game-main e present-submit
  (registrados via `w64_dynprio_protect_self`, mesmo ponto onde já
  ganham affinity big), threads internas da DXVK/JIT/áudio (não são
  guest threads).
- **Anti-starvation:** teto de **12 s** rebaixado → **relief de 4 s** em
  prioridade base mesmo se o fps continuar baixo, repetindo o ciclo.
  Worker sempre tem janela periódica em peso total para o trabalho de
  streaming/load que a main espera.
- **Libera** com fps ≥ 23 sustentado ≥2 s (histerese 20–23), pausa,
  pré-jogo ou reset do contador de presents — sempre restaurando o
  **base nice exato** de cada worker.
- `SetThreadPriority` durante demotion atualiza o base; o aplicado é o
  alvo rebaixado (base above-normal novo aplica na hora, sem demotion).
  Worker que nasce durante demotion já nasce rebaixado; nice rebaixado
  herdado do criador é desfeito no registro quando não demoted. Saída
  do worker desregistra antes de publicar `exited` (sem race de reuso
  de tid; `ESRCH` no apply também limpa a entrada).
- Kill-switch: **`HP_DYNPRIO=0`** = comportamento anterior exato (nice
  só via `SetThreadPriority`, herança caso contrário). Default: ligado.
  `HP_DYNPRIO_DELTA=2` é o A/B suave sem rebuild.
- Telemetria (só transições, ≥2 s entre linhas por construção):
  ```
  [dynprio] on delta=5 slow<20.0fps fast>=23.0fps min_presents=1800 cap_nice=12 (HP_DYNPRIO=0 off)
  [dynprio] protected role=game-main ktid=1234
  [dynprio] protected role=present-submit ktid=5678
  [dynprio] state=demote reason=slow_frame fps=11.5 presents=54321 workers=42 changed=30 demoted=30 protected=12 failed=0 demotes=1 reliefs=0 demoted_total_ms=0
  [dynprio] state=restore reason=relief fps=12.0 presents=54465 workers=42 changed=30 demoted=0 protected=12 failed=0 demotes=1 reliefs=1 demoted_total_ms=12000
  [dynprio] state=demote reason=relief_end fps=11.0 ...
  [dynprio] state=restore reason=fps_recovered fps=27.5 ...
  ```

### 8. Polling ocioso — `user32.c`, `k32_sync.c`, `android_main.c`, `memreport.c`
Kill-switch único **`HP_IDLE_POLL=0`** restaura os slices fixos antigos.
Default: ligado.
- **MsgWait sem handles:** espera em `g_qcv` (broadcast de post/quit/
  SetTimer/KillTimer) com slice calculado (`hp_idle_slice_ms`): mínimo
  entre deadline do chamador, próximo `WM_TIMER` devido e cadência do
  pump do host (5 ms, só desktop SDL; no Android o pump é NULL), teto
  heartbeat de 100 ms. Era poll de 2 ms.
- **GetMessage:** mesmo slice calculado no lugar do fixo 5 ms UI /
  100 ms outros. Mensagem nova acorda por broadcast, sem esperar slice.
- **MsgWait com handles:** slice de re-checagem da fila com backoff
  2→4→8 ms enquanto nada muda. Latência de handle **inalterada**
  (`w64_wait_objs` acorda no sinal); latência de mensagem numa espera
  longa ociosa cresce ≤6 ms. `ms=0` virou poll único sem dormir
  (antes dormia 2 ms mesmo com timeout 0 — mais correto que o antigo).
- **InitOnce:** backoff 50 µs → 1 ms (teto) enquanto outro thread
  inicializa; latência de conclusão +≤1 ms, uma vez por init contendido.
  Distinto do `spin_backoff` de locks já existente (aquisição) — aqui é
  sleep-poll de espera.
- **cache_save_thread:** marker de boot apagado **uma vez**; sem
  `unlink` em FUSE a cada 2 s pelo resto da sessão.
- **memreport** (diagnóstico): env cacheado uma vez, quit-trigger a
  cada 5 s em vez de 1 s; cadências de report/peek inalteradas.
- `SetTimer`/`KillTimer` agora fazem broadcast em `g_qcv` para waiters
  ociosos recalcularem o slice contra o novo due (sem isso um timer
  novo mais cedo esperaria o heartbeat de 100 ms).
- Telemetria rate-limited na cadência de save de cache (60 s, depois
  300 s):
  ```
  [idle-poll] msgwait_cond_waits=123 getmsg_waits=456 msgwait_slices=789 initonce_waits=12 initonce_backed_off=9
  ```

### Flags de ambiente
| Flag | Default | Efeito |
|---|---|---|
| `HP_DYNPRIO` | on | `=0` restaura prioridade estática antiga |
| `HP_DYNPRIO_DELTA` | 5 (1..8) | tamanho do rebaixamento em nice |
| `HP_IDLE_POLL` | on | `=0` restaura slices fixos antigos (2/5 ms, InitOnce 50 µs) |

## Testes rodados (offline, neste ambiente)
- **`tools/test_wave2.c`** (novo): harness da lógica pura
  `runtime/src/hp_wave2.h` com ASan+UBSan —
  `gcc -O1 -Wall -Wextra -Werror -Iruntime/src -fsanitize=address,undefined tools/test_wave2.c`
  → `OK wave2 logic (dynprio + idle-poll)`. Cobre: alvo de nice
  (normal/below/idle-cap/protegido/clamp de delta), engate só após
  slow sustentado em gameplay, histerese sem flapping, ciclo
  demote/relief anti-starvation em 60 s a 10 fps (reliefs ≥2, nunca
  double-demote), pausa restaura e exige re-sustentar, pré-jogo
  (<1800 presents) nunca engata, reset de contador restaura, backoff
  de poll e aritmética de slice (deadline/timer/pump/heartbeat).
- **Syntax-check:** `gcc -fsyntax-only` em todos os `runtime/src/*.c` —
  todos OK exceto `vorbis.c`, que falha por `third_party/stb/stb_vorbis.c`
  ausente nesta worktree limpa (pré-existente, igual nas branches irmãs,
  sem relação com estas mudanças). Arquivos alterados também com
  `-Wall -Wextra`: só warnings pré-existentes de `cpu64.h`.
  `android/native/android_main.c` não é syntax-checkável aqui (headers
  SDL/JNI/NDK ausentes); as edições nele são declarações weak no padrão
  existente + chamadas guardadas, revisadas visualmente no diff.
- **Audit:** `python3 tools/audit_clean_tree.py` → `AUDIT PASS (148 files clean)`.
- **`git diff --check`** → limpo.
- **Não verificado localmente** (só CI/aparelho prova): build
  Android/Gradle/NDK, link do `.so`, `setpriority` em bionic com os
  ktids reais (permissão de rebaixar thread do próprio processo é
  POSIX padrão; `failed=` no log mostra se algo negar), e qualquer
  efeito em FPS/áudio/input no aparelho.

## Riscos e ressalvas
- **Item 6 × caminho crítico:** job workers NORMAL podem estar no
  caminho crítico do frame (a main espera o job). Rebaixar pode, em
  tese, *piorar* o fps em área limitada por jobs em vez de limitada
  por main/submit. Mitigações: só sob slow sustentado, delta moderado,
  relief periódico, histerese, A/B sem rebuild (`HP_DYNPRIO=0` ou
  `HP_DYNPRIO_DELTA=2`). O log `[dynprio]` + `[stutter]` durante
  demote vs relief é a evidência para decidir manter/reduzir/desligar.
  Default ligado é decisão do revisor/Eai — está sinalizado aqui.
- **Item 6 × base forçado:** com `HP_DYNPRIO` ligado, worker sem
  `SetThreadPriority` ganha base nice 0 explícito (semântica Windows
  NORMAL) em vez de herdar o nice do criador. Se algum worker dependia
  de herdar prioridade alta do criador sem pedir, ele perde isso —
  `HP_DYNPRIO=0` restaura a herança exata.
- **Item 6 × race de spawn:** `SetThreadPriority` numa thread que ainda
  não registrou (janela entre `linux_tid` publicado e `thread_main`
  registrar) pode ser sobrescrito pelo base lido no spawn — mesma
  classe de race do código anterior (apply no spawn sobrescrevia
  setpriority direto). Janela pequena, sem corrupção.
- **Item 8 × latência de mensagem:** MsgWait com handles em espera
  longa pode entregar mensagem até ~6 ms mais tarde (slice 8 ms).
  Input de gameplay não passa por MsgWait ocioso longo (main está em
  frame), mas se aparecer atraso de input em menu, `HP_IDLE_POLL=0`
  isola. GetMessage/MsgWait-sem-handles acordam por broadcast —
  latência igual ou menor que antes.
- **Item 8 × timer patológico:** `WM_TIMER` vencido/período 0 tem piso
  de slice de 5 ms (o slice antigo da UI), sem virar spin de 1 ms;
  timer pode disparar ≤5 ms tarde, como antes.
- **Item 8 × pump do host:** onde `w64_user32_pump` está setado
  (desktop), o slice continua 5 ms — comportamento antigo preservado;
  o ganho é no Android (pump NULL), que é o alvo.

## O que observar no aparelho (runtime.log)
1. `[dynprio] state=demote` só em gameplay pesado (não em loading/menu);
   comparar fps `[stutter]`/`[dxgi]` em demote vs relief vs
   `HP_DYNPRIO=0`. `changed/demoted/protected/failed`: `failed>0`
   repetido = setpriority negado, item 6 inerte (reportar).
2. Áudio sem underrun novo (`[xaudio2] underruns`, `[wasapi] blocks
   short`) — workers de áudio com base <0 são protegidos, mas conferir.
3. `[idle-poll]` crescendo devagar em menu/idle (cond_waits/getmsg_waits
   baixos = wakeups eliminados); input em menu sem atraso novo;
   `WM_TIMER` (se o jogo usa) sem atraso visível.
4. Save/load normal, nenhum crash novo em `mali_crash_log.txt`.
5. A/B honesto: `HP_DYNPRIO=0` e `HP_IDLE_POLL=0` isolam cada item sem
   rebuild, via env do launcher.

## Itens fora e por quê
- **1. Escala dinâmica de resolução:** mexe em resolução/swapchain —
  proibido sem ordem explícita do Eai ("nunca mexer nessa parte") e
  risco direto do bug de imagem pequena já visto.
- **2. Frustum culling:** decisão de visibilidade é do jogo/DXVK; sem
  acesso a draws/cena fora da DXVK interna, qualquer culling nosso
  seria chute com risco de sumir geometria.
- **3. Ordenação de draws:** idem — ordem de draw é estado interno da
  DXVK (fonte fora do repo); reordenar fora dela quebra transparência/
  estado.
- **4. Staging pool:** alocação/upload de recursos é interna à DXVK;
  sem fonte no repo não há onde plugar pool sem inventar.
- **5. Overdraw:** redução de overdraw é mudança de renderização
  (depth prepass, descarte) dentro da DXVK/jogo, risco de imagem;
  `useEarlyDiscard` já está ligado no Mali.
- **7. Warmup:** ver evidência acima — inviável sem API nova no plugin
  DXVK ou captura de shaders; nada foi fingido.
- Não duplicado das waves anteriores: affinity preferencial, spin
  backoff de locks, backpressure de compilação, lock contention, io
  coalesce, memcache de save, LRU pak e spike profiler não foram
  recriados (base `d0bca4c` não os tem; mecanismos aqui são outros:
  nice dinâmico ≠ affinity/backpressure, sleep-poll backoff ≠ spin
  backoff de aquisição).

## Regras absolutas — confirmação
- ResizeBuffers/CreateSwapChain/resolução interna/SurfaceView/buffer
  count: **não tocados** (nenhum arquivo de gfx/swapchain no diff).
- `re7.exe`: não tocado nem presente na worktree.
- VRAM 1800, `dxvk.gplAsyncCache=False`, `dxvk.minSwapchainLatency=False`,
  ADPF, caminho MP4/AMediaCodec, `mali_crash_log.txt`: nenhum arquivo de
  config DXVK/launcher/MP4 no diff; preservados.
- Clean-room: `tools/audit_clean_tree.py` → **AUDIT PASS**; arquivos
  novos são só `runtime/src/hp_wave2.h`, `tools/test_wave2.c` e este
  relatório.
- Versão continua 0.5.13-exp/54; **bump obrigatório antes de qualquer
  build**, nunca reusar 0.5.13/54. Sem push, sem CI, sem commit.

## Arquivos alterados
```
runtime/src/hp_wave2.h        novo   lógica pura itens 6+8 (máquina + slices)
runtime/src/k32_sync.c        +291/-5 item 6 registry/controller + InitOnce backoff
runtime/src/user32.c          +169/-25 item 8 MsgWait/GetMessage/SetTimer broadcast
android/native/android_main.c +26/-2  feed dynprio + unlink único + telemetria
runtime/src/native_call.c     +5/-1   protect present-submit
runtime/src/memreport.c       +10/-3  item 8 diagnóstico
runtime/src/w64.h             +7      declarações dynprio
tools/test_wave2.c            novo   harness offline (ASan+UBSan)
NEW_OPT_WAVE2_REPORT.md       novo   este relatório
```
