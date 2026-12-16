# Wave3 — itens 3, 6, 7 (local, sem commit/push/build/upload)

Branch `exp/new-opt-wave3` a partir de `d0bca4c` (0.5.13-exp/54, sem bump).
**FPS NÃO provado** — nenhum ganho é afirmado; tudo abaixo é redução de
trabalho/alocação com telemetria para o teste no aparelho decidir.

Regras preservadas: nada de ResizeBuffers/swapchain/resolução/SurfaceView,
nada de `re7.exe`, VRAM 1800 / `gplAsyncCache=False` /
`minSwapchainLatency=False` / ADPF / MP4 AMediaCodec / `mali_crash_log.txt`
intactos. Nada repetido das waves anteriores (backpressure de compilação,
coalescência de leituras, contenção de lock, memcache de save, LRU pak,
profiler de spikes, dynprio wave2, idle-poll wave2).

## Fora de escopo (registrado, não implementado)

- Itens **1, 2, 4, 5** da wave3: fora (DXVK interna / repetido de waves
  anteriores). Nenhum código deles entrou nesta branch.

## Item 3 — Pool reciclável de vozes/buffers de áudio

Evidência do código real antes de codar:

- XAudio2 (`runtime/src/xaudio2.c`): vozes já eram array estático de 128 e
  descritores de buffer um ring fixo por voz — **não havia malloc no caminho
  quente**. O custo repetido era `alloc_voice` varrer linearmente os 128
  slots sob `g_xamu` a cada `Create*Voice`.
- WASAPI (`runtime/src/wasapi.c`): cada `EnumAudioEndpoints` /
  `OpenPropertyStore` / `GetService` / QI de endpoint fazia `calloc` de um
  objeto COM pequeno e `Release_` **nunca liberava** — vazamento por
  ativação repetida durante a sessão inteira.
- `GetMixFormat`/`co_wstr` alocam memória entregue ao guest e liberada por
  ele (`CoTaskMemFree=free`): **não** pooláveis, intocados.

Implementado:

- `xaudio2.c`: free-list explícita de vozes (create/destroy O(1), zero
  memória extra — mesmo array estático), reciclagem exatamente uma vez
  (double-`DestroyVoice` vira no-op em vez de entrada duplicada), fallback
  para a varredura antiga se a contabilidade divergir dos flags `used`,
  exaustão continua retornando `E_OUTOFMEMORY` aos callers. Tudo sob
  `g_xamu` (thread-safe como antes).
- `wasapi.c`: pool por classe de tamanho (`obj_t`/`sub_t`) para objetos
  pequenos recicláveis (enum/coll/props/endpoint/render/clock/volume).
  `K_DEVICE` (singleton) e `K_CLIENT` (dono da pump thread/ring/stage)
  nunca entram no pool. Teto duro: 64 objetos / 64 KiB retidos
  (`hp_wave3.h`); pool cheio → `free()`; pool vazio na alocação → `calloc`
  (caminho antigo). Mutex próprio, só para cirurgia de lista.
- Kill-switch: `HP_AUDIO_POOL=0` restaura varredura linear + calloc-sem-free.
- Telemetria (rate-limited, nos logs periódicos existentes de 10 s):
  `[xaudio2] ... voicepool allocs/reuses/free/exhausted` e
  `[wasapi] ... objpool hits/miss/recycled/dropped/retained`.

## Item 6 — Contenção em menus/cutscenes

Sinais reais existentes: contador de presents + flag `paused` (já
alimentados a cada 2 s por `cache_save_thread` para o duty-cycle do
precompile JIT) e atividade MF (reader decodificando vídeo).

**Menu: sem sinal confiável — documentado, nada fingido.** Presents fluem
em menu e gameplay igualmente; presents travados significam loading (onde
trabalho background deve rodar, não parar). Não há estado de jogo/input
exposto ao runtime que separe menu de gameplay. Portanto a contenção
engata **só** em cutscene (MF ativo) ou pausa, e só reduz trabalho nosso:

- `re2_compat.c`: `hp_mf_video_active()` — timestamp do último open/frame
  decodificado, expira 3 s após o último frame (reader destruído nunca
  deixa contenção travada).
- `hp_wave3.h` + `android_main.c`: máquina de estados alimentada no tick
  existente de 2 s (sem thread/polling novo). Exige 2 amostras MF
  consecutivas para entrar (frame avulso/logo não engata), sai na primeira
  amostra sem MF. Ações:
  - adia o burst de I/O do save periódico de caches DXVK/JIT durante a
    cutscene, com teto de 120 s (cutscene longa não mata a persistência;
    saves de background/exit são caminhos separados, nunca adiados);
  - mixer XAudio2 sem vozes ativas acorda 20×/s em vez de 100×/s durante
    contenção — seguro porque Start/Submit/StartEngine sinalizam a condvar
    (trabalho real acorda na hora; timeout só limita sinal perdido).
    Vozes ativas mantêm a cadência exata antiga.
- Precompile JIT **não** foi tocado (duty-cycle por fps/pausa já existe —
  seria repetir backpressure) e nenhum sinal falso de "paused" é injetado.
- Kill-switch: `HP_CONTAIN=0` (saves nunca adiados, mixer na cadência antiga).
- Telemetria: `[wave3] contain CUTSCENE/OFF/PAUSED ...` nas transições e
  `[wave3] cache save deferred` rate-limited (1ª e a cada 30).

## Item 7 — Descarte gradual de caches sob pressão de memória

Inventário honesto do que é realmente descartável/recriável:

- Pool de objetos de áudio (item 3), pool de frame buffers MF (novo, ver
  abaixo), staging buffer WASAPI retido (grow-only), páginas livres do heap
  (`mallopt(M_PURGE)`, já usado no background).
- **Não** descartáveis e intocados: arena/cache JIT, pipelines DXVK,
  `VirtualAlloc` do guest, page cache do prefetch (evictar pak heads pode
  forçar releitura via FUSE e piorar), ring/stage em uso, vozes estáticas.

Implementado:

- `re2_compat.c`: pool de frame buffers MF — antes `malloc`+`free` de até
  ~3 MiB por frame decodificado (30×/s); agora retém até 4 buffers /
  16 MiB, reusa se a capacidade serve, pool vazio/grande demais =
  malloc/free antigo. Kill-switch `HP_MF_FBUF_POOL=0`. (Bônus de alocação
  do item 7; é o cache descartável grande de verdade.)
- `hp_wave3.h` + `android_main.c`: monitor no tick existente de 2 s lendo
  `MemAvailable/MemTotal` de `/proc/meminfo`. Histerese: entra em pressão
  após 2 amostras consecutivas abaixo de 12% (default), sai acima de 18%;
  **um passo por tick**, máximo 3 por episódio: (1) pool de objetos de
  áudio, (2) pool MF + stage WASAPI >64 KiB não-estagiado, (3) purge do
  heap. Episódio novo só após recuperar acima do limiar alto (sem flap).
  Não roda com app em background (lifecycle já purga lá).
- Kill-switch: `HP_MEMSHED=0`. Limiares ajustáveis sem rebuild:
  `HP_MEMSHED_LOW_PCT` / `HP_MEMSHED_HIGH_PCT`.
- Telemetria: `[wave3] memshed step N (...): freed X bytes, MemAvailable
  P% (M MB)` por passo + linha de boot `[wave3] contain/memshed ...`.

## Arquivos

| Arquivo | Mudança |
|---|---|
| `runtime/src/hp_wave3.h` | novo: lógica pura (caps de pool, contenção, memshed) |
| `runtime/src/xaudio2.c` | free-list de vozes, idle do mixer em contenção, telemetria |
| `runtime/src/wasapi.c` | pool de objetos COM, shed pool/stage, telemetria |
| `runtime/src/re2_compat.c` | sinal MF ativo, pool de frame buffers + shed |
| `android/native/android_main.c` | contenção + memshed no tick de 2 s, deferral de save |
| `tools/test_wave3.c` | novo: harness host da lógica pura |
| `NEW_OPT_WAVE3_REPORT.md` | este relatório |

Sem arquivo `.c` novo (glob do CMake intocado), sem bump de versão.

## Flags (kill-switches)

| Flag | Efeito |
|---|---|
| `HP_AUDIO_POOL=0` | vozes por varredura linear; objetos WASAPI calloc sem free (antigo) |
| `HP_MF_FBUF_POOL=0` | frame buffer MF malloc/free por frame (antigo) |
| `HP_CONTAIN=0` | sem deferral de save; mixer idle na cadência antiga |
| `HP_MEMSHED=0` | nada é descartado sob pressão |
| `HP_MEMSHED_LOW_PCT` / `HP_MEMSHED_HIGH_PCT` | limiares do memshed (default 12/18) |

## Testes (rodados localmente)

- Harness: `cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
  -I runtime/src tools/test_wave3.c` → **all checks passed** (caps de pool,
  entrada/saída/orçamento da contenção, histerese/passos graduais do
  memshed, entrada desconhecida nunca descarta).
- Syntax-check `-Wall -Wextra` de `xaudio2.c`, `wasapi.c`, `re2_compat.c`:
  limpos (5 warnings pré-existentes em `cpu64.h`/código antigo, confirmados
  iguais na árvore sem as mudanças).
- Bloco wave3 de `android_main.c` extraído e syntax-checkado com stubs
  (`-Werror`): OK. **Ressalva:** sem NDK/SDL3 nesta máquina, o
  `android_main.c` inteiro e o caminho `__ANDROID__` de `re2_compat.c`
  (decode MF) não foram compilados aqui — prova de build é o CI, quando o
  Eai mandar subir.
- `git diff --check`: OK. `python3 tools/audit_clean_tree.py`: ver saída no
  reporte ao agente pai.

## Riscos / ressalvas

- Pool WASAPI: objeto com refcount 0 reciclado — guest que usa após Release
  (bug dele, contra o contrato COM) passaria a ver outro objeto em vez de
  memória vazada intacta. Precedente: `mf_Release_` já libera em 0.
  `HP_AUDIO_POOL=0` isola isso num A/B.
- Deferral de save: no pior caso o save periódico atrasa 120 s; kill do app
  nessa janela perde só o delta de cache desde o save anterior (mesmo risco
  já existente entre saves de 300 s, marginalmente maior em cutscene longa).
- Memshed: limiares são chute conservador sem dado do aparelho; telemetria
  mostra se algum dia engata. Se engatar em gameplay normal, subir
  `HP_MEMSHED_LOW_PCT` para baixo (ex.: 8) ou `HP_MEMSHED=0`.
- Pool MF retém até 16 MiB entre cutscenes até o memshed descartar — é
  memória que antes voltava ao heap a cada frame; troca consciente por
  menos malloc/free, com teto e shed.
- Nada disso foi testado no aparelho; FPS/fluidez não provados.

## Roteiro de validação no aparelho (quando o Eai mandar build)

1. Boot até menu: `runtime.log` tem `[wave3] contain on memshed on...`;
   nenhum `memshed step` em uso normal.
2. Cutscene com vídeo MF: `[wave3] contain CUTSCENE` em ~4 s, `OFF` ao
   sair; se um save periódico cair na cutscene, `cache save deferred` e o
   save acontece ao sair (ou após 120 s).
3. Áudio normal (Wwise): linhas `[xaudio2] ... voicepool` com `reuses`
   crescendo após trocas de área; sem `exhausted` novo.
4. Pressão de memória (área pesada longa): se `memshed step` aparecer,
   conferir `freed` > 0 e ausência de crash/engasgo novo; comparar com
   `HP_MEMSHED=0` via property de env se houver suspeita.
5. A/B de regressão: `HP_AUDIO_POOL=0 HP_CONTAIN=0 HP_MEMSHED=0
   HP_MF_FBUF_POOL=0` deve reproduzir o comportamento da 0.5.13-exp/54.
