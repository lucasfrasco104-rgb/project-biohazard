# Wave4 — itens 4, 6, 7 (local, sem commit/push/build/upload)

Branch `exp/new-opt-wave4` a partir de `d0bca4c` (0.5.13-exp/54, sem bump —
bumpar versionName/versionCode para valor novo e único antes de qualquer
build; 0.5.13/54 já existe em dois builds diferentes).
**FPS NÃO provado** — nenhum ganho é afirmado; é redução de alocação/
trabalho secundário com telemetria para o teste no aparelho decidir.

Regras preservadas: nada de ResizeBuffers/swapchain/resolução/SurfaceView,
nada de `re7.exe`, VRAM 1800 / `gplAsyncCache=False` /
`minSwapchainLatency=False` / ADPF / MP4 AMediaCodec / `mali_crash_log.txt`
intactos. Nada repetido das waves anteriores (backpressure de compilação,
coalescência de leituras, contenção de lock, memcache/LRU, profiler,
dynprio/idle-poll wave2, pool de áudio/contenção/memshed wave3).

## Fora de escopo (registrado, não implementado)

- Itens **1, 2, 3, 5** da wave4: fora. Nenhum código deles entrou.

## Item 4 — Scratch buffers por thread (paths/strings)

Evidência: `w16_to_utf8()` (core.c) faz `malloc(len*3+1)` e **todo**
caller faz `free()` logo depois, inclusive nos caminhos que o jogo martela
streamando assets: `CreateFileW`, `NtCreateFile`, `FindFirstFileW/ExW`,
`host_path_w` (todas as APIs W de path: GetFileAttributesW, DeleteFileW,
MoveFileExW, CopyFileW...), família `_wtoi/_wtoi64/_wtof/_wcstod/_wcstoul/
_wcstoui64`, `_wmkdir/_wstat64i32/_wutime64`, printf `%ls` (fmt.c, que
ainda fazia um segundo malloc para o resultado formatado).

Implementado (`runtime/src/hp_wave4.c/.h`, decls em `w64.h`):

- API de empréstimo explícito `hp_scratch_w16()/hp_scratch_dup()` +
  `hp_scratch_release(token)`: 4 slots/thread em TLS (pthread-key, com
  destrutor que libera na saída da thread — sem leak no churn de threads
  entre loads), cada slot cresce 512 B → teto 4 KiB (retido máx. 16 KiB/
  thread que já emprestou). Thread-safe por construção (sem lock).
- Empréstimos aninhados/simultâneos pegam slots diferentes
  (`GetTempFileNameW` usa 2); 5º simultâneo, string >4 KiB, OOM ou
  kill-switch → `malloc`/`free` antigos (fallback exato).
- Sites convertidos: k32_file.c (host_path_w, CreateFileW, FindFirst*,
  NtCreateFile, NtQueryDirectoryFile mask, rename-info, SetCurrentDirectoryW,
  GetFullPathNameW, WriteConsoleW, GetTempFileNameW), fmt.c `%ls` (resultado
  formatado reusa o buf de stack quando cabe, como o ramo narrow já fazia),
  ucrt.c (numéricos + paths acima).
- **Não** convertidos de propósito: strings entregues ao guest ou guardadas
  (CoTaskMem/`utf8_to_w16_dup`, registry, env, nomes de classe) — ownership
  continua malloc; `w16_to_utf8()` original intacto para esses callers.
- Kill-switch: `HP_SCRATCH=0` = sempre malloc (comportamento antigo).
- Telemetria rate-limited: `[wave4] scratch borrows=… fallbacks=… grows=…
  trims=…` a cada 64k empréstimos. Fallback alto = slots insuficientes ou
  strings grandes demais; borrows crescendo sem fallbacks = caminho certo.

## Item 6 — Alívio de ticks/timers secundários sob pressão de frame

Sinal existente: contador de presents já amostrado a cada 2 s pelo
`cache_save_thread`. Máquina de histerese pura (`hp_wave4.h`): entra em
pressão após 2 amostras <20 fps, sai após 2 amostras ≥25 fps, banda
20–25 mantém estado; presents parados (loading), pausa ou nenhum present
ainda **não** entram (loading não é pressão de frame) nem saem.

Só trabalho nosso é aliviado — inventário honesto do que existe:

- `android_main.c`: o marcador `.system_boot_incomplete` era
  `snprintf`+`unlink` a cada 2 s para sempre; ele só é criado no boot,
  antes do 1º present. Agora limpa uma vez (kill-switch volta ao antigo).
- `memreport.c` (só existe com `W64_MEMMAP`): scan de `/proc/self/smaps`
  e `peek` são adiados sob pressão, no máximo 3 ciclos (diagnóstico não
  morre de fome). `quit_trigger` **nunca** é adiado (semântica guest).
- `k32_sync.c`: a linha telemétrica `[qpc]` (fflush de runtime.log a partir
  de thread guest a cada ~4M chamadas) é suprimida sob pressão; a contagem
  continua e a próxima linha mostra o total real.
- **Intocados, com motivo:** WM_TIMER/timers do guest e Sleep (semântica),
  feed de presents/paused do precompile JIT (frescura dirige o duty-cycle —
  seria repetir backpressure), cadência de áudio/WASAPI/XAudio2 (wave3 já
  tratou idle; mexer arrisca underrun), report ADPF por frame (regra
  preservada), save periódico de caches (deferral já é a contenção wave3),
  profiler/watchdog/glstat (só com env de diagnóstico; glstat nem tem
  caller hoje). Não há outro tick secundário seguro no caminho default —
  documentado em vez de fingido.
- Kill-switch: `HP_FRAME_RELIEF=0` = pressão nunca é afirmada + unlink
  antigo a cada tick.
- Telemetria: `[wave4] frame-pressure ON/OFF fps=… deferred_reports=…`
  só nas transições (histerese limita a taxa).

## Item 7 — Reciclagem/limpeza escalonada em transições

Estruturas nossas descartáveis reais: `fobj_t` (~1,05 KiB) e `findobj_t`
(~1,3 KiB) eram `calloc`/`free` a cada CreateFile/FindFirst/CloseHandle —
exatamente o burst de um load/mudança de área.

- Pool limitado em `k32_file.c`: até 64 fobj + 16 find retidos (~90 KiB
  pior caso), mutex só para cirurgia de lista, `memset` na reutilização
  (semântica calloc), pool cheio → `free`, pool vazio → `calloc` (antigo).
  Falha de alocação agora retorna erro em vez de deref de NULL (antes
  crashava). Handle é fechado **antes** de reciclar (antes o `free` vinha
  antes do `w64_handle_close`).
- Detecção de transição (`hp_wave4.h`): presents retomando após ≥2 ticks
  (4 s) parados, em foreground e após o 1º present = load/mudança de área
  (hitch ≥4 s também dispara; limpeza é inofensiva). Pausa reseta o stall
  (background não vira transição no resume). Menu/cutscene/gameplay têm
  presents fluindo e nunca disparam.
- Limpeza escalonada: ao detectar, arma orçamento de 64 passos; a cada
  tick de 2 s devolve no máximo 4 structs ao heap (find primeiro, depois
  fobj acima do piso de 8), frees fora do lock — sem reter o pico do load
  pela sessão inteira e sem burst de frees. Geração de trim também faz
  cada thread encolher **um** slot scratch ocioso >512 B por empréstimo.
  Não é o memshed wave3: gatilho é transição (não MemAvailable) e alvos
  são pool de file objects + slots scratch (não áudio/MF/stage/heap purge).
- Kill-switch: `HP_TRANSITION_CLEANUP=0` = sem pool e sem limpeza
  (calloc/free antigos).
- Telemetria: `[wave4] transition detected…`, `[wave4] staged cleanup
  freed=N budget_left=M` por tick ativo, `[wave4] fileobj pool recycled=…
  reuses=… dropped=… pooled=…` a cada 16k reciclagens.

## Arquivos

| Arquivo | Mudança |
|---|---|
| `runtime/src/hp_wave4.h` | novo: lógica pura (slots, histerese, transição, passo) |
| `runtime/src/hp_wave4.c` | novo: scratch TLS, estado pressão/transição (glob do CMake/host pega sozinho) |
| `runtime/src/w64.h` | decls wave4 |
| `runtime/src/k32_file.c` | pool fobj/find + staged step + sites scratch |
| `runtime/src/fmt.c` | `%ls` via scratch + buf de stack |
| `runtime/src/ucrt.c` | numéricos/paths via scratch |
| `runtime/src/memreport.c` | deferral smaps/peek sob pressão (limitado) |
| `runtime/src/k32_sync.c` | linha `[qpc]` suprimida sob pressão |
| `android/native/android_main.c` | marcador 1× + feed presents/paused p/ wave4 no tick de 2 s |
| `tools/test_wave4.c` | novo: harness host |
| `NEW_OPT_WAVE4_REPORT.md` | este relatório |

Flags env são lidas uma vez e cacheadas (`env_from_property` roda antes
das threads de cache/jogo, então o valor da property é o que vale).

## Flags (kill-switches)

| Flag | Efeito |
|---|---|
| `HP_SCRATCH=0` | conversões sempre malloc/free (antigo) |
| `HP_FRAME_RELIEF=0` | sem pressão, sem deferral, unlink a cada tick (antigo) |
| `HP_TRANSITION_CLEANUP=0` | sem pool de file objects, sem limpeza escalonada (antigo) |

## Testes (rodados localmente)

- Harness ASan+UBSan (`-fno-sanitize-recover=all`, leak-check incluso):
  `cc -std=c11 -Wall -Wextra -Werror -Wno-sign-compare
  -fsanitize=address,undefined -Iruntime/include -Iruntime/src
  tools/test_wave4.c runtime/src/hp_wave4.c -lpthread` → **all checks
  passed** nos dois modos (default e os 3 kill-switches em 0): sizing/
  slots, histerese completa (entrada/banda/stall/pausa/boot), transição
  (hitch curto não dispara, pausa não dispara, uma vez só), limites do
  passo, empréstimos aninhados/5º fallback/oversized/surrogate/NULL,
  8 threads × 2000 empréstimos, note_presents ponta a ponta.
  (`-Wno-sign-compare` é por warning pré-existente em `cpu64.h:372`.)
- Syntax-check `-Wall -Wextra` limpo: hp_wave4.c, k32_file.c, fmt.c,
  ucrt.c, memreport.c, k32_sync.c. Bloco alterado de `android_main.c`
  (cache_save_thread) extraído e syntax-checkado com stubs weak
  (`-Werror`): OK. **Ressalva:** sem NDK/SDL3 nesta máquina, o
  `android_main.c` inteiro não foi compilado aqui — prova de build é o CI,
  quando o Eai mandar subir.
- `git diff --check`: OK. `python3 tools/audit_clean_tree.py`: ver reporte.

### Correção pós-revisão (bloqueante de compilação)

O revisor reprovou: `android_main.c` inclui `w64.h`, que já declara
`hp_wave4_note_presents(uint64_t, int)` (`w64.h:188`) e
`hp_wave4_relief_on(void)` (`w64.h:192`), e o diff tinha adicionado
redeclarações em `android_main.c:54-55` — a primeira com
`unsigned long long`, conflitante em LP64 (`uint64_t` = `unsigned long`).
O syntax-check com stubs acima não pegou porque não incluía o `w64.h` real.

Correção: apagadas as duas decls duplicadas de `android_main.c:54-55`;
restam só as de `w64.h`. Nenhuma outra mudança (ressalvas menores do
revisor ficam registradas, não corrigidas agora).

Prova (TU mínimo incluindo o `w64.h` real, `-Iruntime/include
-Iruntime/src`, `-std=c11 -Wall -Wextra -Werror -Wno-sign-compare
-fsyntax-only`):

- Pré-correção: `w64.h` + as duas linhas duplicadas extraídas do arquivo
  → erro reproduzido: `conflicting types for 'hp_wave4_note_presents';
  have 'void(long long unsigned int, int)'` vs `w64.h:188`
  `void(uint64_t, int)` {aka `void(long unsigned int, int)`}.
- Pós-correção: `w64.h` + linhas reais extraídas de `android_main.c`
  (`g_w64_paused`, decl de `hp_present_count`, bloco do tick
  `presents`/marker/`hp_wave4_note_presents`) + ponteiros de função com
  os tipos exatos `void (*)(uint64_t, int)` e `int (*)(void)` apontando
  para `hp_wave4_note_presents`/`hp_wave4_relief_on` → compila limpo.
- Harness ASan+UBSan re-rodado: `all checks passed` nos dois modos
  (default e os 3 kill-switches em 0).
- `python3 tools/audit_clean_tree.py`: AUDIT PASS (149 files clean).
  `git diff --check`: OK.
- Ressalva mantida: sem NDK/SDL3 nesta máquina, o `android_main.c`
  inteiro segue sem compilação local — prova de build é o CI, quando o
  Eai mandar subir. FPS continua não provado.

## Riscos / ressalvas

- Scratch: ponteiro emprestado usado após release (bug de caller futuro)
  veria o próximo empréstimo da mesma thread em vez de memória liberada.
  Sites convertidos foram auditados um a um; nenhum guarda o ponteiro.
- Pool fobj: guest que usa handle após CloseHandle (bug dele) pode ver um
  objeto reciclado em vez de memória liberada — mesma classe de risco do
  pool wave3, isolável com `HP_TRANSITION_CLEANUP=0`. Handle reusado por
  outro arquivo já tinha esse problema antes do pool.
- Pressão: limiares 20/25 fps são conservadores sem dado do aparelho; se
  `[wave4] frame-pressure ON` aparecer em gameplay normal fluida, é sinal
  de fps real baixo — a telemetria mostra. O alívio em si é pequeno de
  propósito (só telemetria nossa); não esperar FPS disso.
- Transição: load com presents fluindo (loading screen animada a >0 fps
  sem stall de 4 s) não dispara a limpeza — pool só retém até o teto e
  recicla normalmente; nada quebra, só não encolhe.
- Retenção nova: ≤16 KiB/thread (scratch) + ≤90 KiB (pool) no pior caso,
  com teto duro e limpeza escalonada pós-load.
- Nada testado no aparelho; FPS/fluidez não provados.

## Roteiro de validação no aparelho (quando o Eai mandar build)

1. Boot até menu/gameplay: sem crash; após ~1 min, `runtime.log` pode ter
   `[wave4] scratch borrows=…` com fallbacks baixos e
   `[wave4] fileobj pool … reuses` crescendo em trocas de área.
2. Load/mudança de área com tela parada >4 s: `[wave4] transition
   detected` ao retomar + `staged cleanup freed=4…` por ~2 s até o piso;
   sem engasgo novo no resume.
3. Área pesada <20 fps sustentado: `[wave4] frame-pressure ON` uma vez
   (não flapa), `OFF` ao recuperar ≥25 fps.
4. A/B de regressão: `HP_SCRATCH=0 HP_FRAME_RELIEF=0
   HP_TRANSITION_CLEANUP=0` deve reproduzir o comportamento da
   0.5.13-exp/54.
