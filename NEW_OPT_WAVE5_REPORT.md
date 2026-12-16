# Wave5 — backpressure auxiliar sob spike (item 3) + thermal headroom (item 6)

Base `d0bca4c`, branch `exp/new-opt-wave5`, versão intacta 0.5.13-exp/54.
Local apenas: sem commit/push/build/upload. FPS **não provado** — só o
teste no aparelho decide.

## O que já existia (não duplicado)

- Ponte Java→native thermal já existia (A2): `Re7Activity.logThermal()`
  lê `PowerManager.getThermalHeadroom(0)` (API 30+, aparelho API 36) e
  manda via `nativeThermalEvent`, que só logava `[thermal]`. O cap
  adaptativo opt-in (`ThermalPolicy`) continua intocado.
- Sinal de presents já existia: `hp_present_count()`
  (`runtime/src/native_call.c`).
- Sweep residual do precompile JIT já tem backpressure próprio — não
  tocado. Prefetch (A1) e cache-save periódico eram os únicos trabalhos
  auxiliares nossos sem gate.
- **MF não é alvo seguro (evidência):** o decode AMediaCodec é síncrono
  no thread do guest — `mf_sr_ReadSample_` (`runtime/src/re2_compat.c:1219`)
  chama `mf_vid_decode_next` (`:809`, `:1233`) direto. Segurar isso é
  segurar a cutscene em exibição / trabalho do guest: proibido. Não há
  fila de preparação MF não-crítica separada no código.
- AutoBackup roda no Launcher, não durante gameplay — fora do alvo.

## Implementado

Novo módulo `android/native/aux_gate.{h,c}` (declarações só no header
próprio; consumidores incluem o header real, sem redeclaração local):

- `hp_aux_gate_wait(what, max_hold_ms)` — segura o thread auxiliar
  chamador enquanto houver hold ativo, rechecando a cada 50 ms, **nunca
  além do teto do chamador** (adiamento limitado; depois procede).
- `hp_aux_note_thermal_headroom(milli)` — entrada da ponte Java.

Item 3 (spike): taxa de presents amostrada em janelas ≥400 ms; entra em
hold com fps < `HP_AUX_SPIKE_FPS` (default 12), sai com fps ≥ entrada+6
(histerese). Presents = 0 (boot) ou taxa desconhecida **nunca** segura —
prefetch durante load do driver não é adiado pela ausência de frames.
Presents travados após frames fluírem (loading/colapso) lê ~0 fps e
segura, limitado pelo teto.

Item 6 (thermal): entra com headroom ≥ 0.85
(`HP_THERMAL_AUX_HEADROOM_MILLI`, default 850), sai ≤ entrada−0.10.
Dado velho (> `HP_THERMAL_AUX_STALE_MS`, default 90 s) ou indisponível
(milli < 0) = fail-open. Java agora também faz poll de headroom a cada
15 s (`thermalHeadroomPoll`, API 30+, removido no `onDestroy`) via novo
JNI `nativeThermalHeadroom`, porque evento de status sozinho não pega
cruzamento de headroom; `nativeThermalEvent` alimenta o mesmo estado.
**Nenhuma** mudança de resolução/swapchain/cap de FPS.

Consumidores (só trabalho nosso, não-imediato):

- `prefetch.c`: gate antes de cada chunk de 16 MiB de WILLNEED, teto
  2 s/chunk e orçamento total `HP_PREFETCH_GATE_MAX_MS` (default 30 s,
  0 = nunca adiar); gasto o orçamento, hints prosseguem sem gate.
  Log `[prefetch] ... gate_held=<ms>`.
- `android_main.c` cache-save: gate de até 10 s antes do sync periódico
  JIT/DXVK (60/360/660 s...). Sync de saída/background
  (`nativeSyncCaches`) **nunca** é gated — nenhum save se perde.

Kill-switches: `HP_AUX_SPIKE_GATE=0` (item 3),
`HP_THERMAL_AUX_GATE=0` (item 6). Telemetria rate-limited em
`runtime.log`: `[auxgate] <what> held: reason=spike|thermal|spike+thermal
fps=.. headroom=.. ceiling=..` (máx 1/5 s) e resumo de release com
`total_holds/total_held` (máx 1/30 s, só holds ≥500 ms).

Arquivos: `android/native/aux_gate.h` (novo), `android/native/aux_gate.c`
(novo), `android/native/prefetch.c`, `android/native/android_main.c`,
`android/native/CMakeLists.txt` (aux_gate.c no target main),
`android/app/src/main/java/ch/plum/re7recomp/Re7Activity.java`.

## Fora de escopo (registrado, não implementado)

Itens 1, 2, 4, 5, 7 da fila: DXVK interna / repetição de otimizações
anteriores (backpressure JIT, coalescência, lock, memcache/LRU,
profiler, wave2–4) — branches separadas, nada reaplicado aqui.

## Testes (host)

- Harness ASan+UBSan (`gcc -fsanitize=address,undefined`, stubs só de
  `hp_present_count`/`w64_log`): boot sem presents não segura; 30 fps
  saudável não segura; thermal 0.90 segura até o teto; histerese 0.80
  mantém, 0.70 libera; headroom n/a fail-open; headroom stale
  fail-open; spike com presents travados (fps=0) segura até o teto;
  cada kill-switch desliga só o seu item. **Todos PASS.**
- `gcc -Wall -Wextra -Werror -fsyntax-only` com headers reais:
  `aux_gate.c` + `prefetch.c` OK.
- `android_main.c`/Java: sem NDK/JDK/android.jar no host — conferência
  por símbolos (declaração única em `aux_gate.h`, nenhum conflito no
  tree; imports Build/Context/PowerManager já presentes; chaves
  balanceadas). Compilação real só no CI/aparelho.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver saída
  da sessão (rodados antes do reporte).

## Riscos / ressalvas

- Primeira avaliação após boot nunca segura por spike (amostra inicial);
  fail-open por desenho.
- Janela de fps inclui pausas/loading: pode segurar uma vez até o teto
  ao voltar; limitado e logado.
- Prefetch adiado = warm-up mais tarde; orçamento total impede inanição,
  mas se o gate segurar muito no boot quente, parte do benefício A1 cai.
- Cache-save adiado até 10 s: crash nesse intervalo perde no máximo o
  sync periódico (exit sync intacto).
- Poll Java de 15 s no main thread: `getThermalHeadroom` é leitura
  barata do sistema; custo não medido no aparelho.
- Ganho de FPS/fluidez: **não provado**. O gate só evita competir com
  frame já estourado / aparelho quente.

## Roteiro no aparelho (um teste)

1. Jogar até área que colapsa (entrada da casa) por ~5 min, sair e
   mandar `runtime.log`.
2. Conferir: linhas `[auxgate]` com reason/fps/headroom coerentes,
   `[prefetch] gate_held=`, `[thermal]` como antes, sem regressão de
   save/cache ao reabrir.
3. Se travar/piorar: `HP_AUX_SPIKE_GATE=0` e/ou
   `HP_THERMAL_AUX_GATE=0` isolam o item culpado sem rebuild.
