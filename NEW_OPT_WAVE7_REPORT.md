# NEW_OPT_WAVE7_REPORT — itens 4, 5, 6 (local, sem commit/push/build/upload)

Base: `d0bca4c` (0.5.13-exp/54, sem bump), branch `exp/new-opt-wave7`,
worktree `~/workspace/re7-wave7`. FPS **não provado** — nada aqui foi
medido no aparelho; são reduções de trabalho redundante/disputa com
kill-switch por item.

## Fora de escopo (registrado, não implementado)
- Itens **1, 2, 3, 7** da wave7: fora. Nenhum código deles entrou.
- Não recriado de waves anteriores: scratch wave4, dynprio wave2
  (guest threads), backpressure wave5 (aux gate) / wave6 (áudio),
  sweep JIT (backpressure próprio). Item 6 aqui é limite de **contagem**
  de workers auxiliares, mecanismo distinto.
- Intocados: ResizeBuffers/swapchain/resolução/SurfaceView, re7.exe,
  VRAM 1800, gplAsyncCache=False, minSwapchainLatency=False, ADPF,
  MP4 AMediaCodec, mali_crash_log.txt (diff não contém nenhum deles).

## Item 4 — Consolidação de poll de input por frame
O que já existia: hold-latch de botões por present count em `xinput.c`;
teclado é array simples `g_keys[256]` sem lock/syscall (cache só
adicionaria latência — não mexido); DirectInput é stub sem poll.
Brecha real fechada: `XInputGetState` pegava `g_mu`, revarria o latch
(16 botões) e copiava o pad em **todo** poll, mesmo repetido no mesmo
frame sem mudança.
- Snapshot por pad (`hp_wave7.h` + `xinput.c`) chaveado por
  (present count, geração). Geração sobe em qualquer mudança real em
  `w64_xinput_set` → set entre polls invalida: **zero latência
  adicionada**, packet/botões idênticos (expiração do latch é função do
  present, então hit no mesmo present = resultado de `hold()`).
  Correção pós-review (ressalva item 4): após um hit lock-free, `g_gen`
  é **relido e comparado** com o valor de antes da leitura; se um set
  caiu durante a leitura (geração mudou), o snapshot pré-set é
  descartado e o poll cai no caminho mutex, lendo o estado novo.
- Sem presents (host/loading): janela de 1 ms, ainda invalidada por geração.
- Leitura lock-free com seqlock (retry limitado → caminho mutex);
  fill serializado pelo `g_mu` existente.
- Bônus brecha real: `XInputSetState/GetCapabilities/GetKeystroke/
  GetBatteryInformation` liam `connected` sem sincronização; agora leem
  espelho atômico `g_connected`.
- Kill-switch `HP_INPUT_POLL_CACHE=0` = caminho anterior exato.
- Telemetria rate-limited: `[wave7] xinput poll cache hits/misses` a cada 8192 hits.

## Item 5 — Buffers por thread + macros de log guardado
Brechas reais em `w64_log` (core.c): buffer de 2 KiB na stack,
`strlen` 2×, e `getenv("W64_LOGFILE")` em **toda** chamada enquanto
o logfile não abriu.
- **Correção pós-review (bloqueante): o `HP_LOG=0` foi REMOVIDO por
  completo** (env, `g_log_enabled` e `hp_w7_log_skip_format`). Ele
  retornava antes de qualquer sink, apagando linhas do
  mali_crash_log.txt (stderr redirecionado) e do runtime.log. Não
  existe mais nenhum switch que desliga/pula `w64_log`: toda chamada
  sempre formata e sempre escreve todos os sinks (logcat, stderr →
  mali_crash_log.txt, W64_LOGFILE → runtime.log). Único skip restante
  é em call site explícito (`W64_LOG_IF(w64_trace, ...)` = o
  `if (w64_trace)` que já existia; `W64_LOG_EVERY` só rate-limita as
  telemetrias novas dos itens 4/6).
- Buffer de formatação `__thread` (fallback stack se reentrar na mesma
  thread), `strlen` 1×. Path de `W64_LOGFILE` cacheado só quando visto
  não-vazio; lookup negativo/`fopen` falho **nunca** é cacheado —
  chamada antes do `setenv` do android_main (ou falha transitória)
  retenta na próxima, igual ao corpo anterior, então runtime.log
  nunca se perde de forma permanente.
- Macros em `w64.h`: `W64_LOG_IF(cond, ...)` e `W64_LOG_EVERY(n, ...)` —
  argumentos **não avaliados** quando guard/rate diz não (plain `w64_log`
  sempre avalia os args no call site; documentado). Site quente convertido:
  dispatch `[imp]` em core.c; telemetrias dos itens 4/6 usam `W64_LOG_EVERY`.
- Kill-switch `HP_LOG_EARLYOUT=0` restaura só o corpo anterior
  (buffer na stack/getenv por chamada); nunca pula sink.
- Ressalva: buffer TLS de 2 KiB por thread que loga (dezenas de guest
  threads ≈ dezenas de KiB de TLS, sem alocação no caminho quente).

## Item 6 — Limitação adaptativa de concorrência de workers em spikes
Workers nossos durante gameplay: prefetch (fadvise por arquivo),
cache-save (pipeline cache + JIT sync a cada 60/300 s), memreport
(scan de smaps, opt-in). Guest threads e mixer/pump de áudio **nunca**
são gated.
- Gate compartilhado único em core.c, lógica pura em `hp_wave7.h`:
  cap normal 4 → 1º spike 2 → spikes consecutivos (2ª entrada em 5 s)
  ou sustentado (>500 ms) 1. Entrada: idade do present ≥60 ms ou
  <18 fps/250 ms; saída com histerese (idade <40 ms e ≥24 fps).
- Fail-open: sem presents ou stall ≥2 s (pausa/loading) = cap normal;
  acquire espera no máx. `max_wait_ms` (prefetch 20, cache-save/memreport
  50) e depois prossegue (bypass contado) — trabalho nunca é descartado
  nem estacionado.
- Kill-switch `HP_AUX_CONC=0` = acquire/release no-op.
- Telemetria rate-limited em transição de cap/espera:
  `[wave7] aux-conc <what> cap/active/acquires/waits/bypass` (1/64).
- Ressalva honesta: são ≤3 workers auxiliares, então o cap normal (4)
  nunca limita; o efeito é só serializar (cap 1) em spikes seguidos.
  Ganho de FPS não provado.

## Testes
- Harness `tools/test_wave7.c` ASan+UBSan: **PASS** (cache hit/miss por
  geração/present/janela/clock-backwards; rate do `W64_LOG_EVERY`
  (harness atualizado: asserts do `hp_w7_log_skip_format` removidos
  junto com a função);
  caps/histerese/consecutivo/pausa fail-open; gate com 6 threads
  serializando em cap 1, bypass fail-open sem travar).
  `cc -std=c11 -Wall -Wextra -fsanitize=address,undefined -g -I runtime/src tools/test_wave7.c -o /tmp/test_wave7 -pthread && /tmp/test_wave7`
- Syntax com headers reais (`-fsyntax-only -I runtime/include -I runtime/src -I gfx`):
  core.c, xinput.c, memreport.c, prefetch.c OK (único warning é
  pré-existente em cpu64.h:372). android_main.c não compilável no host
  (sem SDL3/JNI neste worktree) — mudança lá é include + acquire/release
  em volta do bloco existente, mesma declaração de hp_wave7.h.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (148 files clean)**.
- Prova de sink (grep): nenhum `return` dentro de `w64_log`; nenhum
  `HP_LOG` além de `HP_LOG_EARLYOUT` no código (só a menção histórica
  neste relatório); `hp_w7_log_skip_format`/`g_log_enabled` ausentes;
  sinks logcat + stderr + `g_logf`/`fflush` presentes incondicionais.
- `git diff --check`: limpo. Sem bump (build.gradle intocado).
- Arquivos: `runtime/src/hp_wave7.h` (novo), `runtime/src/xinput.c`,
  `runtime/src/core.c`, `runtime/src/w64.h`, `runtime/src/memreport.c`,
  `android/native/prefetch.c`, `android/native/android_main.c`,
  `tools/test_wave7.c` (novo), este relatório.
