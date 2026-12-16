# Wave9 — itens 6 e 7 (local, sem commit/push/build/upload)

Base `d0bca4c`, branch `exp/new-opt-wave9`, worktree `~/workspace/re7-wave9`.
Versão intacta: `0.5.13-exp` / code 54 (sem bump, como pedido).
**FPS não provado** — nenhum teste no celular foi feito; isto é redução de
overhead de telemetria nossa em pico, com efeito esperado pequeno e só
durante pico de dt/calor.

Itens 1–5: **fora do escopo desta wave** (não implementados, não tocados).

## Item 6 — Espaçamento adaptativo de telemetria secundária

Flag: `HP_TELEM_ADAPT=0` desliga (default ligado). Só telemetria nossa;
`w64_log`, `w64_fatal`/backtrace, handler de crash e o sink
`mali_crash_log.txt` **nunca** são espaçados, enfileirados ou pulados.
A linha `[thermal]` em si sempre sai (é esparsa e é a evidência de
correlação); quem espaça são os coletores periódicos.

### 6a. Pico de dt — `[stutter]`/`[spike]` (`gfx/hp_d3d11.cpp`)
Evidência: a cada 150 frames o present thread ordenava os dts e emitia
`[stutter]` via `w64_log` (mutex + stderr + `fflush` do logfile), e cada
dt ≥ 250 ms emitia `[spike]` na hora — I/O de log dentro do frame justo
durante o pico.
- Decisão por chunk de 150f (`hp_w9_defer_decide`, lógica pura em
  `runtime/src/hp_wave9.h`): entra em deferral se o pior dt do chunk
  ≥ 80 ms; histerese: mantém deferido na faixa 45–80 ms; emite quando um
  chunk vem bom (< 45 ms).
- Tetos duros, o que vier primeiro: **600 frames** ou **10 s** de idade da
  janela. Colapso (150f já levando > 10 s, ex. log conhecido de 300
  presents/71 s) emite na hora e nunca defere.
- Contadores não se perdem: buckets e gp/cp/susp acumulam pela janela
  estendida inteira; percentis saem do ring de dt (item 7); a linha sai
  como `[stutter] <N>f ... | defer_chunks=<k> coalesced_spikes=<m>`
  (formato de campos preservado — `LogSummary.java` lê `p50=/p99=/max=`,
  não o literal `150f`; conferido no parser).
- Spikes durante o deferral vão pro ring fixo e saem coalescidos numa
  linha `[spike]` só (pior dt + somas gp/cp/susp + `coalesced=` +
  `overwritten=`), respeitando o teto existente de 50 linhas `[spike]`;
  se o teto já estourou, a contagem ainda sai no sufixo do `[stutter]`.
- Fora de pico: linha idêntica à anterior (`150f`, mesmos índices de
  percentil 75/142/148 — provado no harness).
- Ressalva: se o processo crashar durante um deferral, o resumo/spikes
  pendentes (telemetria, ≤ 10 s/600f) não chegam ao log. O diagnóstico de
  crash em si não passa por aqui e continua imediato.

### 6b. Calor — profiler e memreport (processo principal)
Sinal: status térmico do Android que já chega em
`android_main.c:nativeThermalEvent` → `hp_w9_thermal_note()`
(`runtime/src/hp_wave9.c`, estado puro em `hp_wave9.h`).
- Nível sobe na hora com o status (moderate ×2, severe ×4, critical+ ×8,
  teto ×8) e desce **um degrau por 10 s** sustentados em ≤ light —
  histerese assimétrica, status oscilando não oscila o período.
- Profiler (`core.c`, só com `W64_PROF`): amostragem 250 Hz
  (`g_slot_mu` + `func_of` por thread) espaça até 32 ms; dump/`[sys]`
  (leitura de `/proc` + sysfs) espaça até 60 s no máximo. Amostras e
  contadores acumulam; linha `[prof]` ganha `telem_spaced=1` quando ativo.
- Memreport (`memreport.c`, só com `W64_MEMMAP`): `report()` (walk de
  `/proc/self/smaps`) defere no máximo 3 relatórios seguidos sob calor e
  o próximo imprime `deferred_reports=`/`skipped_peeks=`; `peek()` pula
  em ×4+. `quit_trigger()` é funcional, não telemetria: continua a 1 Hz.
- Linha própria `[wave9] telem spacing xN ...` é rate-limited (1/30 s) e
  reporta `suppressed=` — contagem não se perde.
- `HP_TELEM_ADAPT=0`: multiplicador sempre 1, períodos pré-wave9 exatos.

Não tocado de propósito: watchdog (`W64_WATCH`, opt-in raro), `[dxgi] fps`
(1 linha/300f), eventos térmicos/de memória do Java (event-driven),
`HP_RESLOG`/`HP_TEXLOG` (opt-in; relatório do reslog é no caminho de
criação de recurso, espaçar mudaria semântica de pico de memória).

## Item 7 — Ring buffers fixos de diagnóstico

Flag: `HP_DIAG_RING=0` desliga (default ligado; sem ring, volta o
`dts[150]` pré-wave9 e o deferral do item 6a fica inativo, porque os
percentis precisam cobrir a janela estendida).

Auditoria das filas/listas nossas (evidência no código da base):
| Alvo | Estado na base | Ação |
|---|---|---|
| `dts[150]` do `[stutter]` | array fixo, janela dura de 150f, sort destrói ordem | **ring fixo 600** (`hp_w9_dt_ring_t`) |
| spikes dt ≥ 250 ms | log imediato por spike (teto 50) | **ring fixo 64** (`hp_w9_spike_ring_t`) + flush coalescido |
| fila de mensagens user32 | já ring fixo 4096 com mutex, drop avisado 1× | não tocado (input do guest, não diagnóstico; wave2 mexeu em user32) |
| tabelas do profiler / live-alloc / todo / steam | já fixas (8192/8192/8192/arrays) | nada a fazer |
| lista do prefetch | realloc com teto 512, boot-only, liberada | não tocado (não é diagnóstico; waves 5/7/8 mexeram em prefetch) |
| `ResTrack` do HP_RESLOG | 1 alocação/recurso, vida amarrada ao recurso | ring não substitui sem mudar semântica; documentado, não tocado |
| `w64_log` | mutex + fflush por linha | **rejeitado** enfileirar: atrasaria o sink `mali_crash_log.txt` |

Rings (`hp_wave9.h`, header próprio, sem redeclaração conflitante —
funções puras são `hp_w9_thermal_state_*`, exportadas são
`hp_w9_thermal_note`/`hp_w9_telem_*` declaradas em `w64.h`):
capacidade fixa, zero alocação após init, overwrite-oldest **contado**
(`overwritten` cumulativo, reportado no flush), mutex por ring
(thread-safe; no present é lock sem contenção por frame — custo honesto
de poucos ns, só com o ring ligado). 64 spikes > máximo possível num
deferral de 10 s com dt ≥ 250 ms (~40), então overwrite não deve ocorrer
no uso pretendido; se ocorrer, é contado, nunca silencioso.

`hp_wave9.c` entra pelo glob existente `runtime/src/*.c`
(`android/native/CMakeLists.txt` e `tools/build_host_lazy.sh`); o plugin
DXVK inclui o header por caminho relativo (`../runtime/src/hp_wave9.h`),
só `static inline`, nenhum símbolo novo pra linkar, nenhuma mudança de
ABI `hp_host_api_t`.

## Arquivos
- Novos: `runtime/src/hp_wave9.h`, `runtime/src/hp_wave9.c`,
  `tools/test_wave9.c`, este relatório.
- Editados: `gfx/hp_d3d11.cpp` (bloco stutter), `runtime/src/core.c`
  (profiler), `runtime/src/memreport.c`, `runtime/src/w64.h`
  (declarações), `android/native/android_main.c` (1 chamada no evento
  térmico, depois do log).
- Intocados: ResizeBuffers/swapchain/resolução/SurfaceView, `re7.exe`,
  VRAM 1800, `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF,
  MP4/AMediaCodec, sink `mali_crash_log.txt`, versão.

## Testes (locais, sem build de APK)
- Harness ASan+UBSan `tools/test_wave9.c` + `runtime/src/hp_wave9.c`:
  **ALL WAVE9 TESTS PASS** — histerese térmica (sobe na hora, desce
  1 degrau/10 s, flap quebra a sequência), deferral (entra ≥80, faixa
  45–80 segura, sai <45, tetos 600f/10 s, colapso nunca defere),
  índices de percentil idênticos aos antigos em n=150, ring de dt
  (overwrite-oldest contado e ordenado, snapshot, clear mantém
  contadores), ring com 4 threads × 10k pushes (total/overwritten
  exatos), ring de spikes (drain/overwrite), rate-limit com
  `suppressed` reportado, flag por env e ponta-a-ponta do lado main em
  processo filho (`HP_TELEM_ADAPT=0` ⇒ mult sempre 1 mesmo em shutdown;
  default ⇒ severe = ×4). Único warning: sign-compare pré-existente em
  `cpu64.h:372` (fora do escopo; harness usa `-Wno-error=sign-compare`).
- Compat C++ do header (como incluído em `hp_d3d11.cpp`, mesmas formas de
  chamada do present thread): TU equivalente compilada e rodada com
  ASan+UBSan, OK.
- Syntax com headers reais: `hp_wave9.c`, `core.c`, `memreport.c` OK
  (`cc -fsyntax-only -Iruntime/include -Iruntime/src`).
  `hp_d3d11.cpp` e `android_main.c` **não** compilam neste worktree limpo
  por falta dos headers gerados do DXVK (`d3d11_4.h`) e SDL3/JNI —
  limitação pré-existente do checkout, não desta mudança; a prova de
  build continua sendo o CI, que não foi disparado (sem upload).
- `python3 tools/audit_clean_tree.py`: PASS.
- `git diff --check`: limpo.

## Ressalvas
- Ganho de FPS **não provado** e esperado pequeno: o que sai do caminho
  é I/O de log + sort durante pico e coleta periódica sob calor; os
  coletores 6b só rodam com `W64_PROF`/`W64_MEMMAP` ligados.
- Default ligado nas duas flags (kill-switch `=0`), seguindo o padrão do
  `HP_STUTTER`. Se o revisor/Eai preferir opt-in, é trocar o default em
  `hp_w9_env_on` nos dois call sites.
- Resumo deferido pode atrasar até 10 s/600f e se perder num crash
  (telemetria apenas; crash log intacto).
- Mutex do ring de dt por frame no present (sem contenção) vs. escrita
  direta anterior no array.
