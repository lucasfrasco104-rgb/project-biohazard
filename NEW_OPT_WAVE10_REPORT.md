# NEW_OPT_WAVE10 — itens 6+7 (local, sem subir)

Base `d0bca4c`, branch `exp/new-opt-wave10`, worktree `~/workspace/re7-wave10`.
Sem bump: continua `0.5.13-exp/54`. Sem commit/push/build/upload.
Itens 1–5: **fora desta wave** (não implementados aqui, registrados como
pendentes de outra wave). FPS: **não provado** — nada aqui foi testado no
celular; os ganhos possíveis são de contenção de boot (item 6) e de
memória em sessão longa com trace ligado (item 7).

Regras absolutas respeitadas: nenhum toque em
ResizeBuffers/swapchain/resolução/SurfaceView, `re7.exe`, VRAM 1800,
`gplAsyncCache=False`, `minSwapchainLatency=False`, relatório ADPF
(inalterado, só leitura dos mesmos valores), MP4/AMediaCodec,
`mali_crash_log.txt`.

## Item 6 — lote dinâmico em worker nosso (`HP_BATCH_ADAPT=0` desliga)

Alvo real encontrado: o único worker auxiliar nosso com lote real e
divisível é o **prefetch de boot** (`android/native/prefetch.c`), que
emitia `posix_fadvise(WILLNEED)` em chunks fixos de 16 MiB. O chunk agora
adapta entre **1 e 32 MiB**, começando nos mesmos 16 MiB:

- **Encolhe na hora** (metade, piso 1 MiB) sob pressão de frame ou
  latência de chunk lenta (>500 µs/MiB; chunk de 16 MiB > 8 ms).
- **Cresce devagar** (dobra, teto 32 MiB) só após 3 chunks rápidos
  consecutivos (<125 µs/MiB) sem pressão de frame. Banda neutra no meio
  segura tamanho e sequência = histerese.
- **Trabalho nunca descartado**: budgets por categoria e total de bytes
  advised idênticos; só muda o tamanho de cada syscall. O loop continua
  até advised == want (provado no harness com script de latência/pressão).
- **Folga de frame**: EMA de actual/target dos mesmos valores já
  reportados ao ADPF (`host_adpf_report_frame` em
  `runtime/src/native_call.c` chama `hp_w10_frame_note` antes da lógica
  ADPF; funciona também com `RE2_ADPF=0`). Pressão >1,25× target,
  folga <0,90×, sinal velho (>2 s) ou ausente = desconhecido.
- **Fail-open**: antes do primeiro present (janela normal do prefetch) a
  pressão é desconhecida e só a latência do chunk manda; observação
  inválida segura o tamanho atual, que nasce no default pré-wave10.
  `HP_BATCH_ADAPT=0` volta ao chunk fixo de 16 MiB sem nem medir tempo.
- Telemetria rate-limited por construção: `batch=/sh=/gr=` na linha
  `[prefetch]` que já existia (1 por categoria por boot).

Workers avaliados e **não** tocados, com evidência:

| Worker | Por que fora |
|---|---|
| `cache_save_thread` (android_main) | Sem lote divisível: 2 syncs opacos (JIT/DXVK) a cada 300 s; caches proibidos |
| Mixer XAudio2 / pump WASAPI | Lote = frames de áudio; adaptar arrisca underrun/latência audível |
| Threadpool/timers (k32_sync) | Trabalho do guest; atrasar/agrupar muda semântica |
| Precompile JIT (Rust) | Território JIT; duty-cycle já alimentado por fase |
| Workers async do DXVK | DXVK proibido nesta wave |
| Profiler/memreport | Só diagnóstico (`W64_PROF`/`W64_MEMMAP`), sem lote de produção |

Ressalva honesta: o prefetch é de boot, então na prática a adaptação é
guiada principalmente pela latência do chunk (contenção de storage/FUSE
com o boot); o sinal de frame só entra se o prefetch ainda estiver
rodando quando os presents começam. Não é um otimizador de gameplay.

## Item 7 — expiração gradual de cache secundário (`HP_COLD_EXPIRE=0` desliga)

Alvo real encontrado: `g_mem` em `gfx/hp_d3d11.cpp` — mapa diagnóstico
do trace D3D11 (buffer → cópia CPU do conteúdo), populado só quando a
classificação `HP_D3DTRACE` rodou. Entradas **nunca eram apagadas**:
cópias acumulavam a sessão inteira e ponteiros de recursos mortos
ficavam no mapa. Agora:

- Cada entrada ganha `touch_frame` (Map/UpdateSubresource e leitura no
  trace renovam).
- Sweep a cada 300 presents, **só com folga de frame** (EMA de dt
  ≤90% do período alvo; sem sinal — ex. `HP_STUTTER=0` — nunca roda,
  fail-open), **só se o mapa está grande** (≥64 entradas ou >8 MiB de
  cópias), apagando só entradas frias (≥1800 presents sem toque,
  ~60 s a 30 fps) em **passos limitados**: scan ≤256, erase ≤8,
  cópias ≤2 MiB por sweep (uma entrada gigante pode sair sozinha).
  `try_lock`: o present nunca espera pelo mutex do trace.
- Apagar só perde um hash do trace (vira `?` até o próximo
  Map/Update repovoar). O jogo nunca lê esse mapa.
- Telemetria rate-limited: `[wave10] cold-expire ...` no primeiro
  sweep que apaga e depois no máximo a cada 1800 presents.

Candidatos avaliados e **rejeitados**, com evidência:

| Cache | Por que fora |
|---|---|
| `g_kinds` (native_call, 16k entradas) | BSS estático: expirar libera 0 bytes e quebra as cadeias de probe do open-addressing (método some → reclassifica, podendo cair em `NK_GENERIC` e perder kind especial) |
| `g_kfast` (L1 512) | BSS estático: libera 0 bytes, só piora hit rate |
| JIT / DXVK / Mesa | Proibidos explicitamente |
| `read_buf` do Steam RemoteStorage | É dado de save em trânsito; proibido |
| Frame NV12 do MF (345 KiB) | Guest-visível, caminho lê sem checar null; mexer é risco no MP4 |
| Lista do prefetch | Já liberada ao fim de cada categoria |
| Heap/guest, handles, vregs | Memória do guest, não descartável |

Ressalva honesta: em sessão normal (sem `HP_D3DTRACE`) o `g_mem` fica
vazio e o item 7 não faz nada — não existe, nesta base, outro cache
secundário nosso com heap descartável. O valor é bounding de memória
em sessão longa de diagnóstico e remoção de ponteiros mortos do mapa.

## Arquivos

- `runtime/src/hp_wave10.h` — lógica pura (lote, pressão de frame,
  expiração) + flags; incluído de C e C++, sem tocar `w64.h`.
- `runtime/src/hp_wave10.c` — sinal de pressão (atomics), entra pelo
  glob `runtime/src/*.c` do CMake e do build host.
- `runtime/src/native_call.c` — `hp_w10_frame_note` no caminho ADPF.
- `android/native/prefetch.c` — chunk adaptativo + telemetria.
- `gfx/hp_d3d11.cpp` — `touch_frame` + sweep de expiração.
- `tools/test_wave10.c` — harness host.

## Testes (locais, sem build de APK)

- Harness ASan+UBSan: `cc -std=c11 -Wall -Wextra -Werror
  -fsanitize=address,undefined -Iruntime/src tools/test_wave10.c
  runtime/src/hp_wave10.c -lpthread` → `test_wave10: all ok`
  (também com `HP_BATCH_ADAPT=0 HP_COLD_EXPIRE=0` no ambiente).
  Cobre: shrink/grow/histerese/piso/teto, trabalho nunca descartado
  (soma das fatias == want), EMA de pressão/folga/stale/rejeição de
  spike, wrapper, gate de sweep, idade, budget scan/erase/bytes,
  simulação de sweep (quentes sobrevivem, passos limitados), flags.
- Syntax com headers reais: `hp_wave10.c`, `prefetch.c` e
  `native_call.c` (host e `-D__ANDROID__`) com `-Wall -Wextra`.
- `gfx/hp_d3d11.cpp` inteiro **não** compila local: headers
  `d3d11_4.h`/`dxgi1_6.h` vêm do DXVK preparado só no CI. O sweep foi
  extraído verbatim para um TU C++ espelho (mesmo `Mem`/mapa/mutex) e
  compilou+rodou com ASan+UBSan apagando exatamente 8 de 200 entradas.
  A prova final desse arquivo é o CI, quando/se subir.
- `python3 tools/audit_clean_tree.py` e `git diff --check`: ver saída
  no relatório ao pai.

## Ressalvas

- FPS não provado; nenhum teste no celular.
- Item 6 atua no boot; item 7 só com trace ligado. Ambos default ON
  com kill-switch próprio (`HP_BATCH_ADAPT=0`, `HP_COLD_EXPIRE=0`),
  fail-open para o comportamento pré-wave10.
- Se o reviewer preferir, os dois itens são independentes: dá para
  subir um sem o outro (arquivos separados, flags separadas).
