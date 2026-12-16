# Wave12 — itens 2 (timers CNTVCT), 4 (false sharing), 6 (yield backoff)

Base `d0bca4c` (0.5.13-exp/54, sem bump), branch `exp/new-opt-wave12`,
worktree `~/workspace/re7-wave12`. Só itens 2, 4 e 6; itens **1, 3, 5
e 7 fora de escopo, não implementados**. Sem commit/push/build/upload.
FPS **não provado** — nenhum teste no celular foi feito.

Não tocado: ResizeBuffers/swapchain/resolução/SurfaceView, `re7.exe`,
VRAM 1800, `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF,
MP4/AMediaCodec, `mali_crash_log.txt`. QPC/GetTickCount hot-paths das
waves anteriores não foram recriados: a classificação
`W64_HLE_FAST_GET_TICK{,64}`/`QPC`/`YIELD` em `core.c` já existia e
foi mantida; o que mudou foi a implementação por trás dela.

## Item 2 — `timeGetTime`/`GetTickCount64` (e `GetTickCount`) via CNTVCT

Verificação prévia: QPC **já** era fast-path CNTVCT
(`w64_qpc`, escala fixa 10 MHz = QPF reportado). Os outros três
**não**: `GetTickCount` ia por `w64_now_ns()/1e6`
(`clock_gettime(CLOCK_MONOTONIC)`) no fast-path do JIT e no HLE,
`GetTickCount64_` e `timeGetTime_` chamavam `clock_gettime` direto.

Implementação (`w64_tick_ms()` em `k32_sync.c`, política pura em
`runtime/src/hp_wave12.h`, declaração em `w64.h`):

```
tick_ms = anchor_ms + qpc_ticks_desde_init / 10000
```

- `anchor_ms`: `CLOCK_MONOTONIC` em ms amostrado em bracket
  (antes/depois da leitura de `cntvct_el0`, ponto médio) no init
  único já existente do QPC. Época antiga preservada (ms desde boot,
  erro <1 ms de truncamento no init) — nenhum salto visível ao guest.
- Taxa **exatamente** a do QPC (mesmo `cnt0`, mesmo multiplicador
  fixed-point `hp_w12_qpc_mul`, mesma fórmula de antes): tick e
  QPC/10000 diferem só pela constante `anchor_ms`, nunca derivam.
  Divisão por constante 10000 compila para multiply mágico.
- Monotonicidade: CNTVCT é monotônico, escala positiva, divisão
  truncada — tick nunca anda para trás dentro do processo. Delta
  unsigned: correto através de wrap do CNTVCT; `GetTickCount`/
  `timeGetTime` truncam para 32 bits e wrapam como no Windows.
- Hot path: 1 acquire load do flag `ready` (igual ao QPC) + leitura
  `cntvct_el0` + escala. Sem syscall, sem lock. Init continua sob o
  mutex existente, publicado com release store.
- Todos os chamadores unificados: JIT fast-path
  (`W64_HLE_FAST_GET_TICK{,64}` em `w64_jit.c`), HLE
  `GetTickCount_`/`GetTickCount64_` (`k32_sync.c`) e `timeGetTime_`
  (`win_more.c`) — um valor, uma época, uma taxa.
- Flag `HP_TICK_CNTVCT=0`: volta ao caminho exato antigo
  (`clock_gettime` via `w64_now_ns()/1e6`), lida uma vez no init.
  Sem `cntfrq` (host x86) o fallback é o mesmo.
- Telemetria rate-limited: contador TLS-batched (flush a cada 8192,
  igual ao QPC), log `[tick] calls=... source=...` a cada ~4M
  chamadas; linha de init `[qpc] ... tick=cntvct_el0|clock_gettime(...)`.

Ressalva: o tick passa a avançar na taxa do CNTVCT escalado para
10 MHz, não mais na do `CLOCK_MONOTONIC` do kernel. As duas taxas
são a mesma fonte de hardware no G99, mas um desvio de ppm entre
elas (arredondamento do multiplicador) é possível em teoria —
limitado a <0,1 ms/dia nas frequências testadas no harness, e tick
vs QPC (o par que o guest compara) é exato por construção.

## Item 4 — `alignas(64)` só onde há evidência

Tipos `hp_w12_counter64_t`/`hp_w12_counter32_t` (1 contador/linha,
static asserts de tamanho/alinhamento) em `hp_wave12.h`. Sem flag de
runtime: alinhamento é layout, não comportamento. Só structs host;
nenhum layout guest/ABI mudou.

| Alvo | Evidência | Mudança |
|---|---|---|
| `g_spin_{cs,srw,ev}_{acq,futex}` | Incrementados por threads contendidas em cores/clusters distintos; 6 contadores de 8 B empacotados false-shareavam 1 linha | 1 contador/linha (384 B) |
| Config QPC/tick vs contadores de chamadas | `cnt0/mul/freq/t0` lidos em **toda** chamada QPC/tick em todo core; `g_qpc_calls` RMW-flushado por muitas threads na mesma linha invalidava a config | Config read-mostly numa linha (`g_qpc_cfg`, assert 64 B); `g_qpc_calls`/`g_tick_calls` cada um na sua |
| `wobj_t.signaled` | Spinado por waiters de evento + futex; compartilhava linha com `owner/mu/cv` (escritas de mutex/cond invalidavam os spinners) | Linha própria |
| `wobj_t.spinners`, `wobj_t.multi_waiters` | CAS de admissão WFE / registro multi-wait; compartilhavam a linha de `waiters`, lida por wakers a cada post/set | Linha própria cada (count/waiters já tinham) |
| `g_woa_fast_waiters[64]` (WaitOnAddress) | Buckets de 4 B empacotados: registrar num endereço invalidava 15 buckets vizinhos lidos por wakers em outros cores | 1 bucket/linha (4 KiB) |

Detalhe que o static assert pegou: `_Alignas(64)` numa declaração
com vários declaradores aplica-se a **cada um** (a config virou
320 B, cada campo na sua linha — pior). Corrigido para um declarador
alinhado + resto da linha; asserts de `sizeof==64` ficaram como
prova. Idem `g_yield_stats` (item 6). Em `wobj_t`, os campos quentes
foram movidos para o fim: `_Alignas` só pad antes do campo, então
campo quente no meio tem a linha re-preenchida pelos campos frios
seguintes. Asserts de offset provam cada campo quente no início da
sua linha (base já era 64-alinhada em `wobj_alloc`).

Auditados e **não** mexidos, com motivo: `cs_lock_t`/`srw_t` já são
1 lock/linha e `state/owner/waiters` são acessados juntos pelo
mesmo contender/holder — separar adicionaria linhas tocadas por
operação. `g_w64_com_calls`/`g_slot_calls` só são escritos com
profiler ligado (diagnóstico, não gameplay). Custo: `wobj_t` cresce
~192 B/objeto (nunca liberado; centenas de objetos = dezenas de KiB).

## Item 6 — backoff em `Sleep(0)`/`SleepEx(0)`/`SwitchToThread`

Antes: `sched_yield()` incondicional nos três (HLE + fast-path JIT
do `SwitchToThread`) — syscall e, havendo thread pronta no core,
context switch com perda de localidade, mesmo em poll loop apertado
onde o produtor roda noutro core e só precisa de nanossegundos.

Política (`w64_yield_backoff()` em `k32_sync.c`, pura em
`hp_wave12.h`, estado por thread):

- Só **rajada** pausa: chamadas com gap >2 ms (ex.: 1×/frame) ou a
  primeira da thread fazem `sched_yield()` como antes. O gate usa
  `w64_tick_ms()` (item 2, barato vs a syscall que pode evitar).
- Numa rajada, no máximo 3 chamadas consecutivas retornam após
  pausa escalonada de 16/64/256 `cpu_relax` (total ≤336 hints); a
  seguinte **sempre** `sched_yield()` e reseta. Produtor pronto no
  mesmo core é atrasado por no máximo 3 pausas limitadas — nunca
  segurado esperando progresso.
- `SwitchToThread` continua retornando 1 nos dois caminhos (o código
  antigo sempre alegava switch; retornar 0 na pausa mudaria
  comportamento visível sem benefício provado).
- `Sleep(>=1)` **intocado**: encurtar sono real quebra frame pacing
  e pode matar de fome o produtor que o sleeper espera. Esperas
  internas que precisam ceder para progresso (ex.: SRW writer-wait,
  InitOnce) também não foram tocadas.
- Flag `HP_YIELD_BACKOFF=0`: `sched_yield()` incondicional antigo.
- Telemetria rate-limited: contadores TLS-batched (flush a cada
  1024 eventos) `paused`/`yielded` numa linha só (escritos juntos
  pelo mesmo flush — true sharing), log `[yield] paused=...
  yielded=...` a cada ~1M pausas + linha de init com o estado da flag.

Ressalva honesta: se o guest usa `Sleep(0)`/`SwitchToThread` como
espera por produtor **no mesmo core** em rajada, as 3 pausas atrasam
esse produtor um pouco antes do yield garantido; se o produtor está
noutro core, evita-se syscall/context-switch à toa. Qual caso domina
no RE7 só o log no celular diz (`paused` vs `yielded` + dt com a
flag ligada/desligada). Ganho de FPS: **não provado**.

## Testes (locais, sem build de APK)

- Harness ASan+UBSan: `cc -std=c11 -Wall -Wextra -Werror
  -fsanitize=address,undefined -Iruntime/src tools/test_wave12.c`
  → `test_wave12: all ok`. Cobre: escala em cntfrq
  1/10/13/19,2/24/26/100 MHz (erro ≤1 ms até 1 h, ≤2 ms em 24 h
  simuladas; tick no init == anchor); monotonicidade e consistência
  exata `tick == anchor + qpc/10000` em 200 mil passos pseudo-
  aleatórios; wrap 32-bit e wrap do CNTVCT; política de yield
  (sequência 16/64/256/yield, yield garantido a cada 4 em 10 mil
  chamadas, gate de rajada >2 ms, clock para trás); layout dos
  contadores (stride 64, linhas distintas, cauda quente tipo wobj).
- Syntax com headers reais (host): `k32_sync.c`, `win_more.c` e
  `w64_jit.c` (`-DW64_LAZY_JIT`) com `-Iruntime/src -Iruntime/include`
  → ok, só o warning pré-existente em `cpu64.h:372`.
  `hp_wave12.h` + `w64.h` nas duas ordens → ok.
- Cross aarch64: sem sysroot neste host (`bits/libc-header-start.h`
  ausente) — os arquivos completos não foram syntax-checked para
  ARM64; o asm `mrs cntvct_el0/cntfrq_el0` (mesmo padrão já existente
  no QPC) foi verificado freestanding com
  `clang --target=aarch64-linux-gnu -ffreestanding -nostdinc`.
  Build de verdade continua sendo o CI, quando/se o Eai mandar subir.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver
  saída na entrega. Diff: `k32_sync.c`, `w64.h`, `w64_jit.c`,
  `win_more.c` modificados; `runtime/src/hp_wave12.h`,
  `tools/test_wave12.c` e este relatório novos. Nada commitado.
