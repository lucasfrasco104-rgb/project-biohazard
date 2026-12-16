# NEW_OPT_WAVE8_REPORT — itens 6 e 7 (local, sem commit/push/build/upload)

Base `d0bca4c` (0.5.13-exp/54, sem bump), branch `exp/new-opt-wave8`,
worktree `~/workspace/re7-wave8`. Itens 1–5: fora desta wave (não
implementados aqui). FPS: **não provado** — nada disto foi testado no
celular; é redução de contenção/retenção com teto, não promessa de FPS.
Regras preservadas: sem ResizeBuffers/swapchain/resolução/SurfaceView,
sem patch em re7.exe, VRAM 1800, gplAsyncCache=False,
minSwapchainLatency=False, ADPF, MP4 AMediaCodec e `mali_crash_log.txt`
intactos (nenhum switch pula sink de log; telemetria nova vai pelo
`w64_log` normal).

## Inventário (evidência, antes de codar)

Filas internas nossas na base:
- **Prefetch de boot** (`android/native/prefetch.c`): lista de até 512
  arquivos, `posix_fadvise(WILLNEED)` em chunks de 16 MiB back-to-back,
  sem espaçamento — única fila bulk não-urgente nossa sem pacing. ← item 6
- Precompile JIT (`jit/src/precompile.rs`): já tem duty-cycle/sleep por
  fatia e sinal presents/paused — não mexer (seria repetir trabalho).
- Fila de mensagens user32, `_Concurrent_queue` CONCRT, ThreadpoolWork:
  semântica do guest — espaçar/descartar mudaria comportamento do jogo.
- Filas de áudio WASAPI/XAudio2: já têm cap na base — não recriar
  (cap aux era wave7, branch separada, fora da base).

Buffers grandes nossos:
- **Frame preto NV12 compartilhado do shim MF** (`g_mf_nv12_frame`,
  640×360×1.5 = 345600 B): alocado no init das vtables e retido a
  sessão inteira, mesmo após a cutscene acabar. ← item 7
- `mf_frame_buf_t` por frame decodificado: já refcounted e liberado.
- Chunk de 256 KiB do buffering MP4, buffer de fonte, lista do
  prefetch: já liberados no fim do uso. Buffer do vorbis pertence ao
  stream aberto (não é temporário); rbuf do Steam é leitura async
  pendente do guest (não liberar).

## Item 6 — profundidade/espaçamento da fila do prefetch

`runtime/src/hp_wave8.h` (decisão pura) + `android/native/prefetch.c`:
- Burst limitado: a cada 32 MiB aconselhados (2 chunks), a thread
  detached de baixa prioridade faz `sched_yield()` + sleep de 2 ms,
  espaçando a profundidade da fila de readahead que criamos enquanto o
  boot/load compete por storage/CPU.
- **Nada é descartado**: todo chunk continua aconselhado; o caller
  nunca espera (thread detached, nice +10 como antes).
- Teto de adiamento: no máximo 1500 ms de sleep acumulado; atingido o
  teto, **fail-open** (hints restantes sem espaçamento, `pace_capped=1`
  no log). Com os budgets padrão (640+96 MiB) são ~23 yields ≈ 46 ms.
- Env (snapshot na thread chamadora, como os budgets):
  `HP_W8_PF_PACE=0` desliga; `HP_W8_PF_BURST_MB` (16–512, padrão 32),
  `HP_W8_PF_SLEEP_MS` (0–20, padrão 2),
  `HP_W8_PF_MAX_DELAY_MS` (0–10000, padrão 1500).
- Telemetria rate-limited por natureza: 1 linha no fim
  (`[prefetch] done ... pace_yields=N pace_delayed=M ms`).

Ressalva honesta: se o FUSE ignorar WILLNEED, o pacing só adiciona
≤ ~46 ms à thread de prefetch (teto 1500 ms) e pode atrasar levemente
as categorias seguintes de hints; benefício depende do log no aparelho.

## Item 7 — liberar buffer temporário grande ao sair do MF

`runtime/src/hp_wave8.h` + `runtime/src/re2_compat.c`:
- Alocação preguiçosa: com o recurso ligado, o frame preto só é
  alocado no primeiro `Lock()` (cutscene com codec real pode nunca
  precisar dele).
- Gatilho real existente: transição MF ativo→inativo = destruição do
  `IMFSourceReader` (Release final) ou Release do último objeto que
  pode `Lock()` o frame. Libera só se `readers==0 && black_users==0`
  (decisão pura `hp_w8_mf_release_ok`); passo limitado único:
  `free` + um `malloc_trim(0)`.
- Segurança anti-UAF: sample/buffer sem `fbuf` e não-áudio é contado
  em `g_mf_black_users` na criação (e, defensivamente, no primeiro
  `Lock()`); o ponteiro entregue ao guest nunca é liberado enquanto o
  objeto vive. Próximo `Lock()` recria o frame sob demanda.
- Ressalvas do revisor corrigidas (2026-12-16, ainda local):
  `mf_buf_Lock_` com `this==NULL` não entrega mais o frame sem objeto
  contado — zera os outs e retorna `E_POINTER` (`0x80004003`, mesmo
  código do shim para ponteiro NULL); OOM ao (re)criar o frame retorna
  `E_OUTOFMEMORY` (`0x8007000E`) em vez de `S_OK` com ponteiro NULL.
  `hp_w8_mf_release_ok` é fail-closed: contadores negativos
  (corrupção/underflow) não liberam — só `readers==0 && users==0`
  exatos liberam (`!= 0` bloqueia, não mais `> 0`).
- `HP_W8_MF_RELEASE=0`: comportamento antigo exato (aloca no init das
  vtables, retém a sessão toda). Flag lida uma vez, no primeiro uso MF.
- Telemetria rate-limited: no máximo 1 linha/10 s
  (`[mf] wave8 released black NV12 frame 345600 B (...)`).

Ressalva honesta: 345600 B é modesto; o ganho é não reter + devolver
páginas via trim após cutscene/menu de vídeo, não FPS. Se o guest
segurar o ponteiro cru após Release do buffer (violação do contrato
COM Lock/Unlock), o comportamento antigo também não protegia outros
buffers — aqui mantemos a retenção enquanto o objeto vive, que é o
contrato.

## Arquivos

- `runtime/src/hp_wave8.h` (novo; header próprio, sem tocar `w64.h`,
  sem redeclaração — `runtime/src` já está no include path do CMake)
- `android/native/prefetch.c` (item 6)
- `runtime/src/re2_compat.c` (item 7)
- `tools/test_wave8.c` (harness)
- `NEW_OPT_WAVE8_REPORT.md` (este)

## Testes (locais, host)

- Harness ASan+UBSan: `gcc -std=c11 -Wall -Wextra -Werror
  -fsanitize=address,undefined -fno-sanitize-recover=all -I runtime/src
  tools/test_wave8.c` → `test_wave8: all ok` (flags/clamps, burst,
  teto fail-open e fronteira exata, release só com readers=users=0,
  incluindo contadores negativos bloqueando — fail-closed).
- Syntax com headers reais: `gcc -fsyntax-only -Wall -Wextra
  -I runtime/include -I runtime/src runtime/src/re2_compat.c` e
  `... -I runtime/src -I android/native android/native/prefetch.c`
  (mesmo include path do CMake) → OK (warnings
  pré-existentes host-only em cpu64.h/mf_sr_Flush_/bs_arg, fora do diff).
  Build Android/NDK não rodado (sem autorização de build) — caminho
  `__ANDROID__` do MF não compilado aqui; mudanças nele são só a
  contagem do reader, fora de `#ifdef`.
- `python3 tools/audit_clean_tree.py` → AUDIT PASS.
- `git diff --check` → limpo. Sem bump (0.5.13-exp/54 intacto).
