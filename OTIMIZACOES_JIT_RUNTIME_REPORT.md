# Otimizações JIT/runtime (frente de PC, local, NÃO subir sem "sobe" explícito)

Data: 2026-12-31. Programador: Cue. Revisão: Zezé (pendente do diff 10112+).
Nada foi commitado, pushado ou disparado. Nenhum versionName/versionCode alterado.

Critério do fork (AGENTS.md): item novo de performance sai OFF/opt-in até prova no
log; só fica no padrão o que baixar (ou não aumentar) ms/p50/p95. Nada aqui muda o
padrão da build.

## 1. Bug real no NEON — `runtime/src/hp_wave13.h` (corrigido)

`hp_w13_copy_fwd`, `hp_w13_copy_bwd` e `hp_w13_memset_ex` com n=17..63 bytes
gravavam só os primeiros 32 B e deixavam o resto sem copiar/preencher. Agora:
laço de blocos de 16 B + bloco final de 16 B sobreposto (overlap com distância
>= 64 B, ou seja, nunca se atropela). Comentário do contrato ajustado:
"disjoint, dst+16 <= src, or overlap with dist >= 64".
`HP_NEON_COPY` continua OFF por padrão no Android (`android/native/android_main.c:566`).
Prova: `tools/test_wave13.c` ("ALL WAVE13 TESTS PASSED") e `tools/test_boundary.c`
("test_boundary PASS").

## 2. `SeCpu` alinhado a 64 B — `jit/src/cpu.rs`, `runtime/src/w64_jit.c`

`struct SeCpu` ganhou `_pad_l1: [u8; 72]` no fim e `#[repr(C, align(64))]`
(C `__attribute__((aligned(64)))`), tamanho 6784 B (era 6712 B), offset de
`l1_cache` preservado em 6704. `w64_jit.c` aloca com `aligned_alloc(64, ...)` com
checagem de NULL (`w64_log` + `return 0`). `_Static_assert(sizeof(SeCpu) == 6784)`
e `_Alignof(SeCpu) == 64` no C; `assert!` equivalentes no Rust.
Motivo: a 10105 perdeu fps com `l1_for` em 13-30% das amostras; a struct de
6712 B deixava `l1_cache` dividindo cache line com o início do `SeCpu` de outra
thread (false sharing).

## 3. `HP_JIT_L1_SECPU=1` ou `=2` — opt-in (default OFF)

Guarda o `ThreadL1` dentro do `SeCpu.l1_cache` (offset 6704) em vez do TLS do
Rust (que no Android é `pthread_getspecific`). `=1` e `=2` ligam (o `=2` é o
mesmo caminho com o `SeCpu` alinhado a 64 B desta rodada). Unset/`0`/qualquer
outro valor = TLS L1 da 10104, caminho antigo intacto. Comentários atualizados
em `arena.rs`, `cpu.rs`, `memory.rs`, `w64_jit.c`. Teste de parse:
`arena::tests::secpu_l1_slot_allocates_once_and_hits` cobre "1" e "2".

## 4. `HP_JIT_L1_ONCE=1` — opt-in (default OFF) — novo nesta rodada

Problema: no caminho padrão (TLS L1), cada CALL direto do guest pagava dois
`l1_for` → dois `pthread_getspecific` por chamada: um em `bump()` (contadores de
direct/tail) e outro em `get_tagged_l1` (lookup do alvo). O sampler da 10104
mostra `libc_other` ~10%, com `pthread_getspecific` no topo.

Mudança:
- `arena.rs`: `get_tagged_l1(target, slot)` agora delega para
  `get_tagged_at(target, l1)` (recebe o `ThreadL1` já resolvido). O miss de L1
  grava a entrada usando o mesmo `l1` (antes chamava `l1_for` de novo); o
  `get_slow_raw` virou `get_slow_raw_at(target, h, l1)` pelo mesmo motivo.
- `lib.rs`: `JitEngine::nt_fast_lookup_at(target, l1)` e
  `nt_fast_lookup_global_at(entry, l1)`; `l1_once_active()` = `HP_JIT_L1_ONCE=1`
  e direct-link inativo (com `W64_JIT_DIRECT_LINK` ligado o site cache tem o
  próprio lookup e o caminho antigo continua valendo).
- `memory.rs`: `bump()` devolve o `ThreadL1` que já resolveu;
  `se_jit_call_nt_direct` reutiliza esse ponteiro no lookup quando
  `l1_once_active()`; senão faz exatamente o caminho de antes
  (`nt_direct_lookup_global`).
- Parse isolado `l1_once_opt_in` com asserts no teste de arena (default off,
  só `"1"`/`" 1 "` liga).
- `memory.rs` `nt_finish_call` (cadeia de tail hops): com `HP_JIT_L1_ONCE=1` o
  `ThreadL1` é resolvido uma vez para a cadeia inteira; cada hop usa
  `bump_at(l1, true)` + `nt_dispatch_one_at(...)` em vez de `bump()` +
  `nt_fast_lookup_global` (antes 2 `l1_for` por hop).
- `lib.rs` `w64_jit_call` e `w64_jit_call_raw`: com `HP_JIT_L1_ONCE=1` o
  `ThreadL1` é resolvido uma vez na entrada e reaproveitado em todos os hops
  do loop de tail.
- `memory.rs` `se_jit_call_nt_guest` (CALL indireto/HLE/COM, helper
  `se_jit_call_nt_guest`): com `HP_JIT_L1_ONCE=1` resolve o `ThreadL1` uma
  vez e despacha por `nt_dispatch_one_at`; sem a flag continua
  `nt_dispatch_one` (que chama `l1_for`).
- Revisão do Zezé incorporada: `l1_once_active()` único `OnceLock<bool>`
  (1 load por CALL), comentário SAFETY em `get_tagged_at`, teste funcional
  `arena::tests::get_tagged_at_uses_the_given_l1_and_records_the_entry`
  (hit, miss sem tocar a entrada errada, independência entre L1s), escopo do
  refactor de `get_tagged_l1` documentado abaixo. `get_tagged_at` é
  `pub(crate)` (ThreadL1 é privado). cargo test --lib: 50 passed.

Ganho esperado: 1 `pthread_getspecific` a menos por CALL direto guest→guest
(2,4-3,2M lookups/s no log 10104), no caminho padrão, sem mudar semântica,
EH, call_depth ou pilha. É opt-in até o log provar.

Nota de escopo (revisão do Zezé): o refactor de `get_tagged_l1` (que agora
resolve `l1_for` uma vez e passa para `get_tagged_at`; o miss de L1 e o
`get_slow_raw_at` também reaproveitam esse `l1`) vale para o caminho padrão
também, fora do switch. É refactor sem mudança de comportamento, só menos
chamadas de `l1_for` por lookup em miss/slow probe; o switch `HP_JIT_L1_ONCE=1`
controla apenas o reuso do `ThreadL1` do `bump()` no CALL direto.
`l1_once_active()` é um único `OnceLock<bool>` (ONCE && !direct-link), 1 load
por CALL. Teste funcional `arena::tests::get_tagged_at_uses_the_given_l1_and_records_the_entry`
cobre hit, miss sem tocar a entrada errada e independência entre L1s; 50 passed.

## 5. `HP_JIT_PAUSE=nop` + telemetria de PAUSE — opt-in (default OFF) — novo nesta rodada

`Mnemonic::Pause` em `jit/src/lower.rs` caía no mesmo `fence()` de
`MFENCE/SFENCE/LFENCE` e virava `DMB ISH` (`0xD5033BBF`) no Cranelift 0.138
(não há IR de YIELD/WFE no Cranelift). No x86 `PAUSE` é só hint de spin-loop,
sem ordem de memória. Quando `HP_JIT_PAUSE=nop` (exato, case-insensitive):
- `Pause` não emite `fence()`; `MFENCE/SFENCE/LFENCE` continuam `DMB ISH`.
- `compute_sync_profile` mantém `Pause` como marcador de sync (TSO 1-2 seguros).
- Contadores compile-time `PAUSE_SITES_TOTAL`/`PAUSE_FENCES_SKIPPED` (custo
  zero no hot path), export `w64_jit_pause_stats`, log `pause=<skipped>/<sites>`
  no `[sys]` (core.c, com clamp do pos antes de cada snprintf).
- Cache lazy com marcador `p1` (`deep_marker()` = `""`/`d1`/`p1`/`d1p1`),
  `maybe_migrate_cache` recusa semear cache com marcador, o rename do cache
  legacy é bloqueado com marcador e, com a flag, o bundle AOT é pulado nesta
  sessão (`aot bundle skipped reason=HP_JIT_PAUSE`).
- `aot_compile.rs` usa `compile_function_for_isa_with_opts(..., false)` (bundle
  sempre no lowering padrão, não lê `HP_JIT_PAUSE` do shell) e o DONE imprime
  `pause=<skipped>/<sites> flags_dead=<dead>/<total>`.
- Teste `lower::tests::pause_no_fence_opt_in_parser_and_codegen` usa
  `make_arm64_isa(false)` e roda em qualquer host: `pause; ret` com flag = 0
  `DMB ISH`, sem flag >= 1; `mfence; ret` com flag >= 1.
Limite: com bundle AOT carregado (sem a flag) os PAUSE do bundle continuam
`DMB ISH`; para o bundle ter o mesmo código seria preciso `--pause nop` no
`aot_compile` + marcador no casamento do nome (mesma via do `--tso 4`).

## 6. Dedup COM: telemetria em lote `__thread` — `runtime/src/native_call.c` (default inalterado)

`g_com_dedup_skipped`/`g_com_dedup_forwarded` e `g_com_arr_skipped`/`g_com_arr_forwarded`
eram `atomic_fetch_add` global por hit (linha compartilhada entre threads; dedup
escalar pulou >2M na 10105). Agora cada thread acumula em TLS e faz flush a
cada `COM_TELEM_BATCH` (1024) eventos; o log a cada ~1M hits continua. Totais
no log são piso (até 1023 por thread que morre sem flush). `com_dedup_enabled()`
e `com_dedup_arr_enabled()` cacheiam o valor imutável em `__thread`. Semântica
de dedup intocada. `tools/test_boundary.c` PASS ("com dedup integration ... ok").

## 7. Testes rodados (host, sandbox aarch64, Rust 1.97.1)

- `cargo test --offline --lib` no `jit/`: 51 passed, 0 failed.
- `cargo check --offline --bin aot_compile`: ok.
- `gcc -O2 -pthread -Iruntime/include -Iruntime/src tools/test_wave13.c -lm`: PASS.
- `tools/test_boundary.c`: PASS.
- `gcc -c -O2 -Wall -Iruntime/include -Iruntime/src -DW64_LAZY_JIT=1 runtime/src/w64_jit.c`: rc=0.
- Sem NDK/javac no sandbox: build Android só em CI, e só com "sobe".

## 8. Como testar no aparelho (sem mudar nada no padrão)

Env via `debug.re7recomp.env` (lido por `env_from_property` no `android_main.c`),
separador `;` (`strtok_r(v, ";", ...)`): ex.:
`adb shell setprop debug.re7recomp.env "HP_JIT_L1_ONCE=1;HP_JIT_L1_SECPU=2"`.
Comparar log de
telemetria com a 10104/10112 no mesmo trecho pesado (2-3 min, celular frio):
ms/p50/p95, amostras de `pthread_getspecific`/`l1_for`/`libc_other` e fps.
Item que não baixar ms/p50/p95 volta a OFF.

## 9. Switches novos desta rodada: valor e rollback

Todos saem OFF/opt-in; o padrão da build é idêntico ao da 10112. O
rollback de cada um é não setar a variável (ou setar o valor de
rollback) via `debug.re7recomp.env`, sem rebuild.

| Switch | Padrão | Liga com | O que muda | Rollback |
|---|---|---|---|---|
| `HP_JIT_L1_SECPU` | OFF (TLS L1) | `=1` ou `=2` | guarda o `ThreadL1` no `SeCpu.l1_cache` (offset 6704) em vez do TLS do Rust | `=0` ou remover |
| `HP_JIT_L1_ONCE` | OFF | `=1` | reusa o `ThreadL1` do `bump()` no lookup do CALL direto/tail/indireto (1 `pthread_getspecific` a menos) | `=0` ou remover |
| `HP_JIT_PAUSE` | OFF (`DMB ISH`) | `=nop` (exato) | `PAUSE` do x86 deixa de emitir `DMB ISH`; usa o bundle AOT `-p1-` se existir, senão pula o bundle e compila em lazy (`p1`) | remover (qualquer outro valor) |
| `HP_YIELD_FUTEX` | OFF (`sched_yield`) | `=1` (exato) | yield tight (gap <= 2 ms) vira `FUTEX_WAIT_PRIVATE` de ate 200 us num word `__thread`; yield isolado continua `sched_yield` | `=0` ou remover |
| `HP_JIT_FLAGS` | OFF (gate 0.5.13) | `=live` (exato) | liga só o dead-flag gating estendido (`flag_live` + 11 mnemônicos) sem fusão extra, `Imul` 1-op nem direct-link; usa o bundle AOT `-f1-`/`-p1f1-` se existir, senão pula e compila em lazy | remover (qualquer outro valor) |
| `HP_DXVK_PRESENT_PROBE` | OFF (botão default ON desde a 10116) | `=1` (exato) | só medição no DXVK 3.2.1 e 2.7.1 (`dxvk_presenter.cpp`): a cada 150 presents loga `avg/max ms` de `wait_pend`, `pre_wf`, `acq`, `acq_rec`, `qpres`, `post_wf`, `post_acq` | `=0` ou remover |
| `HP_JIT_TSO_RMW` | OFF (2 checks por RMW) | `=merge` (exato) | nos RMW de memória sem `LOCK` (`ADD/SUB/INC/DEC/NEG/NOT/AND/OR/XOR`, 2/4/8 B, não-RSP, não-RO) em TSO 3/4, funde load+op+store num único check de alinhamento (fast: `LDAR/LDAPR`+op+`STLR`; cold: `DMB; LDR; DMB; op; STR; DMB` = 3 fences em vez de 4); usa o bundle AOT `-m1-` se existir, senão pula e compila em lazy | remover (qualquer outro valor) |

Os demais switches do PC seguem como nos relatórios de cada onda
(`V600_REPORT.md`, `FIX_10106_REPORT.md`, `FPS_10105_REPORT.md`,
`NEW_OPT_WAVE12_REPORT.md`).

## 10. `HP_YIELD_FUTEX=1` — opt-in (default OFF) — novo nesta rodada

Proposta do lulu (rodada 2, item B): o `w64_yield_backoff` (k32_sync.c) ainda
faz um `sched_yield()` a cada 4 chamadas de `Sleep(0)/SleepEx(0)/SwitchToThread`
e o log 10109 mostra `sched_yield` em 22-32% das amostras. Com
`HP_YIELD_FUTEX=1` (exato, `hp_sched_env_on`), esse yield vira
`FUTEX_WAIT_PRIVATE` num word `uint32_t` `__thread` que nunca muda, com
timeout `HP_YF_TIMEOUT_NS` = 200 us (`hp_worker_yield.h`): a espera sempre
acaba por timeout/EINTR, nunca por lock, e o guest volta a sondar. Só em burst
tight (gap <= 2 ms, mesmo gate do wave12 e do `HP_WORKER_YIELD`, via
`hp_yf_tight_at`); yield isolado (primeiro, gap > 2 ms, relógio para tras)
continua `sched_yield()` como antes. O pause do wave12 continua tendo
prioridade (`else if`), o nap do `HP_WORKER_YIELD` também.

Telemetria: `g_yield_futex_stats` (slept/yielded, linha de cache propria),
flush TLS em lote de 1024, log `[yield-futex] on (...)` e
`[yield-futex] slept=%llu yielded=%llu timeout_us=200`; campos novos
`yield_futex_slept`/`yield_futex_yielded` no `hp_waitmap_t`, delta de janela e
prints `mapa espera_sono_yield` e `[superlog] waitmap` (`futex_slept=`/
`futex_yielded=`). OFF custo: um load relaxed + branch; o tick e o mesmo
`w64_tick_ms` que os outros gates ja pagam.

Testes: `tools/test_worker_yield.c` ganhou `test_yield_futex_tight_gate`
(ALL OK com ASan/UBSan); `tools/test_superlog.c` PASS com os campos novos;
`gcc -fsyntax-only` em `k32_sync.c` e `hp_superlog.c` rc=0;
`tools/test_boundary.c` PASS nos dois modos (com e sem `HP_SUPERLOG=1`).
Nada toca D3D/swapchain/resolucao/re7.exe nem as 5 flags de tela preta.
A/B no log: frame ms, `yield_yielded`, `yield_futex_slept` e a linha
`hosttop sched_yield` do sampler. Sem promessa de FPS antes do log.

## 11. `HP_JIT_FLAGS=live` — opt-in (default OFF) — novo nesta rodada

Item 4 do lulu (modo intermediário de flags mortas): com `W64_JIT_DEEP=0`
(padrão), `flag_live()` devolvia `true` para tudo e 11 mnemônicos extras
(`ADC/SBB/MUL/CLC/STC/CMC/PTEST/SHLD/SHRD/RCL/RCR`) além de `SAHF`/`CMPXCHG`
e `IMUL` 1-op definiam flags incondicionalmente. Com `HP_JIT_FLAGS=live`
(exato, case-insensitive, `flags_live_opt_in`/`flags_live_enabled()`), apenas
o gate de flags (`flag_live` e `is_live_flag_gated_mnemonic`) é ativado via
`Lowerer.flags_live_gating = jit_deep_enabled() || flags_live_enabled()`.
Fusão aritmética/lógica estendida (`lower.rs`), gating de `IMUL` 1-op em
`compute_function_usage` e `direct-link` (`arena.rs`) continuam presos a
`W64_JIT_DEEP=1`.

Segurança de cache e contexto 0.5.15:
- O comentário de `compute_live_flags` (`lower.rs`) registra que o bug de tela
  preta da 0.5.15 (CALL/RET tratando flags como voláteis) já foi corrigido
  restaurando CALL/RET como barreiras; mesmo assim, `HP_JIT_FLAGS=live` sai
  OFF/opt-in como chave de bissecção menor que `W64_JIT_DEEP=1`.
- `jit/src/cache.rs`: `codegen_marker(deep, pause_nop, flags_live)` gera
  `""`, `"d1"`, `"p1"`, `"d1p1"`, `"f1"`, `"p1f1"` (`d1`/`d1p1` já incluem o
  gate). `maybe_migrate_cache` continua recusando migração com qualquer
  marcador não vazio; `open_and_load` procura o bundle AOT com marcador
  (seção 12) e, se não existir, pula o bundle (mesma lógica do `p1`).
- `jit/src/bin/aot_compile.rs`: chama `compile_function_for_isa_with_opts_ex`
  com `pause_no_fence=false` e `flags_live_gating=false` para o bundle offline
  nunca misturar variantes.

Testes: `lower::tests::flags_live_opt_in_parser_and_codegen` (parser,
`is_live_flag_gated_mnemonic`, `clc; xor eax, eax; ret` e `stc; ret`
preservando CF antes da barreira RET) e `cache::tests::codegen_marker_variants`
(todas as 8 combinações). Rollback: remover `HP_JIT_FLAGS` da env.
Nada toca D3D/swapchain/resolução/re7.exe nem as 5 flags de tela preta.
A/B no log: com `HP_JIT_FLAGS=live` o aparelho usa o bundle AOT `-f1-`/`-p1f1-`
se existir; senão pula o bundle e compila em lazy (`f1`, cache frio). Comparar
`flags_dead=`, tempo de compilação, frame ms e ausência de regressão visual
antes de pensar em ligar por padrão. Sem promessa de FPS.

## 12. Bundle AOT com marcador de codegen (`--pause nop` / `--flags live`) — novo nesta rodada

Pedido do Zezé (revisão do `HP_JIT_FLAGS=live`): com `HP_JIT_PAUSE=nop` ou
`HP_JIT_FLAGS=live` o bundle AOT inteiro era pulado, então o A/B media o gate
somado a rodar em JIT lazy frio. Agora o `aot_compile` pode gerar um bundle
compilado com o gate e com sufixo próprio, que o aparelho só procura quando a
env correspondente está ligada:

- `jit/src/bin/aot_compile.rs`: novas flags `--pause fence|nop` (default
  `fence`) e `--flags default|live` (default `default`). O nome do bundle vira
  `re2jit-v8-aarch64-aot-c{caps}-t{tso}-r{reload}-{marker}-{sha16}.bin` quando
  o marcador (`p1`, `f1` ou `p1f1`) não é vazio; o padrão continua exatamente
  `...-t3-r1-{sha16}.bin`. Compila com
  `compile_function_for_isa_with_opts_ex(..., pause_nop, flags_live)`
  (independente de env do shell). `mapped` e `DONE` mostram
  `pause=`/`flags=`/`marker=`.
- `jit/src/cache.rs`: `aot_codegen_marker(pause_nop, flags_live)` público;
  `find_aot_bundle_version`/`find_compatible_aot_bundle` recebem `marker` e
  casam o sufixo `-t{tso}-r{reload}[-{marker}]-{sha16}.bin` exato (um pedido
  `p1` nunca pega bundle padrão e vice-versa). `open_and_load` usa
  `aot_codegen_marker(pause_nop, flags_live)`; se não houver bundle com o
  marcador, loga `[jit] aot bundle skipped reason=codegen_marker marker=...`
  e cai no lazy como antes. `W64_JIT_DEEP=1` continua pulando o bundle
  (`reason=W64_JIT_DEEP`, sem `d1` em bundle). No próprio `aot_compile`, se
  `W64_JIT_DEEP=1` estiver no ambiente do build, o binário recusa (rc=2) e
  avisa, porque fusão/direct-link/Imul 1-op ainda leem `jit_deep_enabled()`
  direto e um bundle sairia deep com nome sem `d1`.
- `tools/build.sh` e `build.sh`: aceitam `--pause` e `--flags` e repassam ao
  `aot_compile` via `EXTRA_AOT_ARGS`.

Testes: `cache::tests::aot_bundle_caps_compat_and_lazy_overlay` estendido
(pedido `p1` não pega bundle padrão; bundle `-p1-` só casa com `p1`; `f1` e
`p1f1` não casam) e `codegen_marker_variants` com `aot_codegen_marker`.
`cargo test --offline --lib`: 53 passed; `cargo check --bin aot_compile`: ok;
`sh -n` em `tools/build.sh` e `build.sh`: ok; `audit_clean_tree.py`: PASS.
Default inalterado (sem env, só o bundle sem sufixo é procurado). Rollback:
remover a env; o bundle com sufixo fica ignorado. Sem promessa de FPS.

## 13. `HP_DXVK_PRESENT_PROBE=1` — sonda opt-in no DXVK 3.2.1 (default OFF)

Adicionado o passo 19 em `gfx/dxvk/prepare_321.py` patcheando
`src/dxvk/dxvk_presenter.cpp` (só telemetria, sem alterar swapchain,
`HP_SWAPCHAIN_MAX3`, `ResizeBuffers`, resolução nem modo de presente).
O `PREPARE_321_SHA256` é recalculado automaticamente pelo próprio script
quando o build rodar.

Quando `HP_DXVK_PRESENT_PROBE=1`, a cada 150 chamadas a
`vkQueuePresentKHR` (e fora do `m_surfaceMutex`, via `Logger::info` ->
`hp_dxvk_log`), emite:

`Presenter: [present-probe] 150f mode=... imgs=... wait_pend=... pre_wf=... acq=... acq_rec=... qpres=... post_wf=... post_acq=... (avg/max ms)`

Campos (contadores `std::atomic` com `memory_order_relaxed`, zerados a
cada janela): `wait_pend` (`m_surfaceCond.wait` por `!m_presentPending`),
`pre_wf` (`waitForSwapchainFence` antes do acquire), `acq`
(`vkAcquireNextImageKHR` em `acquireNextImage`), `acq_rec` (retry após
`recreateSwapChain`), `qpres` (`vkQueuePresentKHR`), `post_wf` e
`post_acq` (fence e acquire pós-present dentro de `presentImage`).
`imgs` registra `m_images.size()` e `mode` o `VkPresentModeKHR` ativo.

Validação no host (sem `third_party/dxvk-321` local): `py_compile` ok;
todas as 16 substituições em `dxvk_presenter.h/.cpp` (passos 8, 9 e 19)
aplicadas com `found=1` sobre o `doitsujin/dxvk` v3.2.1 oficial; helper
C++17 compilado com `g++ -std=c++17 -Wall -Wextra -Werror
-fsanitize=address,undefined` e testado com env `=1` e desligada (reset
de janela e formato validados); `audit_clean_tree.py`: PASS (387 files
clean). Rollback: remover a env ou setar `=0`. Sem promessa de FPS.

## 14. `HP_JIT_TSO_RMW=merge` + contadores de alinhamento TSO + ajustes de log/L1 — opt-in (default OFF)

Itens desta rodada (todos OFF por padrão; default idêntico à 10112):

1. `jit/src/lower.rs`: `tso_rmw_merge_opt_in` / `tso_rmw_merge_enabled()` (OnceLock lendo `HP_JIT_TSO_RMW`, só `"merge"` exato case-insensitive). Campo `Lowerer.tso_rmw_merge`. Para os 9 RMW de memória sem prefixo `LOCK` (`Mnemonic::Add/Sub/Inc/Dec/Neg/Not/And/Or/Xor`) com `op0` em memória, `size` 2/4/8, `identity_mem`, TSO 3/4 (ordem exigida em load e store, `known_aligned` falso nos dois), `emit_mem_rmw_merged` emite UM branch de alinhamento em vez de dois:
   - fast path: `atomic_load(ty)` → ALU no tipo estreito (I16/I32/I64, sem `uextend`/`ireduce` em volta do `atomic_store`) → `atomic_store(ty)`; 2 `mov` só para passar old/new ao merge.
   - cold path: `fence; load; fence; ALU; store; fence` = 3 `DMB ISH` em vez de 4.
   - `tso_atomic_loads += 1` exato (1 `atomic_load` por RMW), então o rewrite LDAR→LDAPR do modo 4 continua com contagem exata.
   - `Add/Sub/Inc/Dec/Neg` continuam chamando `set_add_flags`/`set_sub_flags` com os mesmos operandos (`a`=old, `b`=rhs, `r`=new, `set_cf` igual ao caminho original); `And/Or/Xor` chamam `set_logic_flags(r, w)`. `Not` não seta flags.
   - `can_merge_mem_rmw` exige `tso_rmw_merge && identity_mem && arm_tso_mode != 0 && op0 == Memory && width in {2,4,8} && (tso load && tso store && !aligned nos dois)`. Ou seja, `size==1`, `[rsp]`, RIP-relativo alinhado, `is_sync_func`/`cur_blk_is_spin` com `known_aligned` ou endereços fora do TSO seguem o caminho normal (RMW no RSP não existe no código real).
   - Nova `compile_function_for_isa_with_opts_all(..., pause_no_fence, flags_live_gating, tso_rmw_merge)`; `compile_function_for_isa_with_opts` passa `tso_rmw_merge_enabled()`, `_opts_ex` passa `false` (compatível com chamadas antigas).
   - Telemetria compile-time (custo zero no hot path): `TSO_ALIGN_BRANCHES_TOTAL` (cada `brif` de alinhamento emitido em `mem_load_ex`/`mem_store_ex`/RMW fundido) e `TSO_RMW_MERGED_SITES` (RMW fundidos); `tso_align_stats()` exportado.
2. `jit/src/cache.rs`: `codegen_marker(deep, pause_nop, flags_live, tso_rmw_merge)` agora devolve `String` e acrescenta `m1` quando o merge está ligado (ordem `d1`,`p1`,`f1` (só sem deep),`m1`); `aot_codegen_marker(pause_nop, flags_live, tso_rmw_merge)` idem. `open_and_load` usa `aot_codegen_marker(pause_nop, flags_live, tso_rmw_merge_enabled())` e procura `-m1-` no bundle; sem bundle `m1`, loga `reason=codegen_marker marker=...` e cai no lazy (cache mutável separado com `m1`).
3. `jit/src/bin/aot_compile.rs`: flag `--tso-rmw default|merge` (default `default`; valor inválido rc=2), `mapped`/`DONE` mostram `tso_rmw=` e `tso_align_br=`/`rmw_merged=`.
4. `build.sh` / `tools/build.sh`: aceitam e repassam `--tso-rmw <valor>` em `EXTRA_AOT_ARGS`.
5. `runtime/src/native_call.c` (`hp_dxvk_log`): com `HP_DXVK_PRESENT_PROBE=1` (lido uma vez, `probe_on`), linhas de nível 2 que contêm `[present-probe]` passam mesmo com `HP_DXVK_LOG` no default 3; resto do log DXVK continua filtrado. Custo: 1 comparação de `static int` quando `min` já passou. E no `gfx/dxvk/prepare_321.py` passo 4 (achado do lulu: o encaminhamento ao `hp_dxvk_log` só passava `level >= Warn`, então o `Logger::info` da sonda morria antes de chegar ao runtime): a condição vira `level >= Warn || (level == Info && message.find("[present-probe]") != npos)`. `find` só roda em chamadas `Logger::info` (raras: 1 a cada 150 presents + recreate de swapchain), então não inunda o logcat com info geral do DXVK.
6. `jit/src/memory.rs` (`se_jit_call_nt_direct`, caminho `HP_JIT_L1_ONCE=1`): confere o range `0x14000_0000..0x20000_0000` antes de `nt_fast_lookup_global_at` e, em miss, vai direto a `nt_dispatch_fallback` em vez de chamar `nt_dispatch_one_at` (que repetia o mesmo lookup L1 no miss).
7. `jit/src/memory.rs` (`se_jit_call_nt_guest`, caminho `HP_JIT_L1_ONCE=1`): checa `(0x14000_0000..0x20000_0000).contains(&target)` antes de `l1_for`, evitando `pthread_getspecific`/lookup de `ThreadL1` nas ~51k chamadas HLE/COM por quadro (que caem direto em `nt_dispatch_fallback`). Caminho sem `HP_JIT_L1_ONCE` intacto.
8. `jit/src/lib.rs` + `runtime/src/core.c`: exporta `w64_jit_tso_align_stats(align_br_out, rmw_merged_out)` (padrão weak igual a `w64_jit_pause_stats`, sem alterar o ABI de 9 elementos de `w64_jit_deep_stats`) e imprime `tso_rmw=%llu/%llu` (`merged/align_br`) na linha `[sys]` para medir `HP_JIT_TSO_RMW=merge` no aparelho.

Validação (host, sandbox aarch64): `cargo test --offline --lib`: 55 passed, 0 failed (testes novos `tso_rmw_merge_opt_in_codegen_and_exec` e `tso_rmw_merge_word_and_qword_codegen_and_exec`: 9 RMWs dword e 6 RMWs word/qword em TSO 3 e 4, execução real aarch64 com offsets 0..3 comparando memória e RFLAGS com o caminho normal; contadores `rmw_merged` +18 e `tso_align_br` +36; código fundido 676 vs 704 B nos 9 RMWs e 256 vs 264 B no `inc [rcx]`; DMB ISH 27 vs 36; LDAR=9 no modo 3, LDAPR=9 no modo 4; execução real aarch64 alinhado/desalinhado com memória e RFLAGS idênticos ao caminho normal). `cargo check --offline --bin aot_compile`: ok. `gcc -fsyntax-only -std=gnu11 -O2 -Iruntime/include -Iruntime/src -DW64_LAZY_JIT=1 runtime/src/core.c`: ok. `sh -n build.sh && sh -n tools/build.sh`: ok. `audit_clean_tree.py`: PASS (387 files clean). Sem commit, sem build, versionCode 10112 intacto, 5 flags de tela preta OFF. Rollback: remover `HP_JIT_TSO_RMW` (qualquer valor diferente de `merge` fica OFF). Sem promessa de FPS; medir no aparelho com `[sys]` (`tso_rmw=merged/align_br`), log do AOT e frame ms.

## 15. Cortar TLSDESC/`__thread` dos gates quentes do runtime C (sem tocar no build) — default idêntico

Motivo: `libmain.so` é carregada por `System.loadLibrary` muito depois do boot do linker; o bionic não tem surplus TLS e o linker recusa `R_GENERIC_TLS_TPREL` com `static_offset == SIZE_MAX` (erro "TLS symbol ... in dlopened ... using IE access model" → `UnsatisfiedLinkError`). Logo `-ftls-model=initial-exec` não pode entrar no CMakeLists. Com `-fPIC` (default do NDK), cada acesso a `__thread` sai como TLSDESC: `adrp/ldr/add` + `blr x1` chamando o resolver do linker. Medido com clang-18 (mesmo LLVM 18 do NDK r27) em `--target=aarch64-linux-android29 -O3 -fPIC -ffreestanding -S`: 13 `blr x1` (um por variável `__thread` usada) viram 3 quando os campos ficam num único `static __thread struct` (1 resolver por caminho, endereço base reaproveitado com offsets). Os caches de env imutáveis viraram atômicos globais (1 `ldr` relaxed, sem TLSDESC).

O que mudou (todos com o mesmo valor observável de antes; default da 10113 inalterado):

1. `runtime/src/hp_superlog.h` `hp_sl_batch_on()`: `static int on = -1` com `__atomic_load_n(&on, __ATOMIC_RELAXED)` e `__atomic_compare_exchange_n(&on, &expected, want, 0, RELAXED, RELAXED)` (quem perde o CAS usa `expected`). Não usa `_Atomic` porque o header também é incluído em C++ (`gfx/hp_d3d11.cpp`); builtins valem em C e C++ (testado com gcc `-std=gnu11` e g++ `-std=c++17`).
2. `runtime/src/k32_sync.c` `cs_stats_on_fast()` e `wm_on_fast()`: `static int on = -1` + `__atomic_load_n`/`__atomic_compare_exchange_n` relaxed (mesmos builtins dos outros gates, sem `<stdatomic.h>`); valor idempotente (`cs_stats_on` já tem CAS próprio; `hp_sl_env_on` só faz getenv e só é chamado pelo vencedor do CAS).
3. `runtime/src/native_call.c` `com_dedup_enabled()` e `com_dedup_arr_enabled()`: o cache `__thread int cached` saiu; lê `g_com_dedup_on` / `g_com_dedup_arr_on` (`_Atomic`, já existentes) com load relaxed e CAS na primeira inicialização. Em `com_dedup_arr_enabled`, o `if (!com_dedup_enabled()) return 0;` continua antes de ler `g_com_dedup_arr_on`.
4. `runtime/src/k32_sync.c` `w64_yield_backoff()`: `t_yield, t_wy, t_yf, t_paused, t_yielded, t_wy_slept, t_wy_yielded, t_yf_slept, t_yf_yielded` agora ficam num único `static __thread struct { hp_w12_yield_t yield; hp_wy_t wy; hp_yf_t yf; uint32_t paused, yielded, wy_slept, wy_yielded, yf_slept, yf_yielded; } t;` (`t.yield`, `t.paused`, ...). `t_yf_word` (word do futex, endereço estável passado a `futex_op`) continua separado.
5. `runtime/src/native_call.c`: os 4 contadores TLS da telemetria do dedup COM (`com_dedup_skip_tls`, `com_dedup_fwd_tls`, `com_arr_skip_tls`, `com_arr_fwd_tls`) viraram um único `static __thread struct { uint32_t dedup_skip, dedup_fwd, arr_skip, arr_fwd; } com_tls;`.
6. `runtime/src/w64_jit.c`: `t_secpu`, `t_active_secpu`, `t_sj_frame` viraram um único `static __thread struct { SeCpu *secpu; SeCpu *active_secpu; w64_sj_frame_t *sj_frame; } se_tls;` (usado por `se_dispatch_bridge`, `w64_jit_dispatch`, `w64_jit_sync_fault`, `w64_jit_longjmp`, `w64_jit_eh_call`).

7. `runtime/src/core.c`: `g_log_buf_tls[2048]` + `g_log_depth` viraram `static __thread struct { char buf[2048]; int depth; } log_tls;` (usado por `w64_log`); `t_cur_slot`, `t_reg`, `t_cpu` viraram `static __thread struct { uint64_t cur_slot; treg_t *reg; CPU *cpu; } core_tls;` (usado por `dispatch`, `w64_reset_prof_slot`, `w64_current_hostfn`, `unimpl_import`, `w64_park`, `w64_thread_attach/detach`, `w64_cpu`; `treg_t` virou `struct treg_s` para o ponteiro caber antes da definição). `w64_teb` e `w64_preset_tid` continuam `__thread` globais (usados por outros arquivos via `extern`).

Validação (host): `gcc -fsyntax-only -std=gnu11 -O2 -Iruntime/include -Iruntime/src -DW64_LAZY_JIT=1` em `core.c`, `hp_superlog.c`, `k32_sync.c`, `native_call.c`, `w64_jit.c`: ok. Header em C (`gcc -std=gnu11 -x c`) e C++ (`g++ -std=c++17 -x c++`, mais builtins `__atomic_*` em g++): ok. `tools/test_worker_yield.c` (ASan/UBSan, `-Wall -Wextra -Werror`): ALL OK. `tools/test_superlog.c` (ASan/UBSan): ok. `tools/test_boundary.c` (ASan/UBSan, com e sem `HP_SUPERLOG=1`): PASS nos dois (`rc=0`, 0 erros de ASan/UBSan). `cargo test --offline --lib`: 55 passed, 0 failed. `cargo check --offline --bin aot_compile`: ok. `audit_clean_tree.py`: PASS (387 files clean).

Contagem de TLSDESC (`aarch64-linux-gnu-gcc -O2 -fPIC`, antes = `git show HEAD` vs depois): `k32_sync.o` 296 → 164; `native_call.o` 16 → 28 (as novas estão só nos helpers frios `com_dedup_record/com_arr_record/com_dedup_is_skip/com_arr_is_skip`, que passaram a chamar o gate em vez de ler o `__thread`; `w64_native_call` e `w64_native_call_fast_r` ficaram iguais); `w64_jit.o` 192 → 116 (`se_dispatch_bridge` 132 → 60 relocações; `w64_jit_dispatch` 24 → 24, que são `w64_teb`); `core.o` 104 → 104 relocações (o gcc não reduz a contagem; no clang-18 a mesma lógica de `w64_log` sai 2 → 1 `blr x1` e a de `dispatch` 3 → 2). No gcc o `w64_yield_backoff` sozinho piorou a contagem de chamadas ao resolver (10 → 18 `blr x1`, e o TLSDESC do bloco 40 → 72), porque o gcc não reaproveita a base do struct entre os caminhos; quem compila o app é o clang 18 do NDK r27, e no clang-18 (`--target=aarch64-linux-android29 -O3 -fPIC -ffreestanding -S`) a mesma lógica sai com 13 → 3 `blr x1` (1 resolver por caminho, base do struct reaproveitada com offsets). Ou seja: a redução de resolvers vale para o build real (clang); no gcc host ela só aparece como menos variáveis TLS, não como menos chamadas. Sem commit, sem build, versionCode 10112 intacto, 5 flags de tela preta OFF. Rollback: reverter os 5 arquivos (`hp_superlog.h`, `k32_sync.c`, `native_call.c`, `w64_jit.c`, `core.c`).

## 16. Dedup COM em `native_call.c`: tupla única, helpers `noinline` e caminho quente sem canário — default idêntico
Itens (sem switch novo; `HP_COM_DEDUP=1`, `HP_COM_DEDUP_ARR=0`, `HP_COM_DEDUP_TRYLOCK=0` iguais):
1. `com_dedup_tuple` e `com_arr_tuple` rodam 1x por chamada encaminhada (antes rodavam 2x: em `com_dedup_is_skip`/`com_arr_is_skip` e de novo em `com_dedup_record`/`com_arr_record`). O `memcpy` de 16 B do guest em `NK_DEDUP_BLEND` (e, com `HP_COM_DEDUP_ARR=1`, o `memset` de 128 B + `memcpy` do guest em `com_arr_tuple`) deixam de acontecer duas vezes. Em `!ok` (`poison`), `hp_bnd_com_arr_store` recebe `elems/aux = NULL` (a função já zera por elemento, `hp_boundary.h` l.425) e `count = ~0u`; o `start` mantém o valor original, como antes. No escalar, o `poison` continua idêntico: `a = x; b = ~0ull; c = z; fp = NULL`, nunca é pulado e nunca é descartado pelo trylock.
2. Novos helpers `static __attribute__((noinline))`: `com_dedup_call4` (tupla → `hp_bnd_com_hit` → se hit conta `dedup_skip` e devolve 0; senão chama o guest e grava a tupla já parseada sob `g_com_dedup_mu`, contando `dedup_fwd` e tratando `poison`/trylock/drop exatamente como o `com_dedup_record` antigo), `com_arr_call4` e `com_arr_call8` (idem para array; `call8` lê `rd64(sp+0x28/0x30)` uma vez, usa na tupla e na chamada `ncall8_t`). `w64_native_call_fast_r` e `w64_native_call` passaram a chamar esses helpers; `com_dedup_is_skip`/`com_dedup_record`/`com_arr_is_skip`/`com_arr_record` foram substituídos por `com_arr_skip_hit` + `com_arr_record_parsed` (`inline`). `NK_HAZARD` (`com_gen_bump_uav`) e `NK_CB1` (`com_dedup_invalidate_cb`) seguem fora do arr, depois do forward; `NK_STATE_RESET`/`NK_RELEASE` seguem no ramo sem dedup.
3. `aargs[5]` saiu do frame de `w64_native_call_fast_r`: antes o array forçava `__stack_chk_guard` no prólogo de toda chamada COM (inclusive `NK_REG4`, o caminho mais comum); agora o canário não aparece em `w64_native_call_fast_r`. `com_dedup_call4` mantém `factor[4]` e o canário próprios (o gcc manteve 5 resolvers TLSDESC dinâmicos de `com_tls` porque o helper tem 5 pontos de acesso; no caminho hit só 1 deles roda).
4. Compilação `aarch64-linux-gnu-gcc -O2 -fPIC -fvisibility=hidden -std=gnu11 -DW64_LAZY_JIT=1` (antes = worktree da rodada 15, depois = atual): `w64_native_call_fast_r` 406 → 317 linhas de asm, referências a `__stack_chk_guard`/`__stack_chk_fail` 8 → 0, chamadas ao dedup por COM: antes `com_dedup_is_skip` + `com_dedup_record` (2 `bl`, ou 1 no skip) e agora 1 `bl com_dedup_call4` (o hit conta dentro do helper); `native_call.o` TLSDESC 28 → 40 (as novas estão em `com_dedup_call4` (5), `com_arr_call4`/`com_arr_call8`/`com_arr_record_parsed`/`com_arr_skip_hit` (4), todas frias no hit). `gcc -Wall -Wextra`: só o warning antigo de `cpu64.h:372`; host x86_64 compila (`gcc -O2 -std=gnu11 -DW64_LAZY_JIT=1 -c` rc=0); `audit_clean_tree.py`: PASS (387). `tools/test_boundary.c` com e sem `HP_SUPERLOG=1` (ASan/UBSan): PASS nos dois (ele não compila `native_call.c`, usa stub). Rollback: `git checkout -- runtime/src/native_call.c` (perde também o `com_tls` da rodada 15; para manter só ele, reverter só o diff desta seção).

## 17. `se_dispatch_bridge` mais enxuto (init frio fora do caminho quente) — sem nova flag, default idêntico
Motivo: no asm de `w64_jit.o` (gcc aarch64 `-O2 -fPIC`), `se_dispatch_bridge` (~51k chamadas/quadro: HLE fast + COM fast) estava com 5.564 bytes, 15 `TLSDESC_CALL` (8 `w64_teb` do fallback de `se_teb` quando `gs_base == 0` + 7 `.LANCHOR1`), 8 `getenv` inlined e 12 `__aarch64_cas4_relax` inlined, todos de caminhos frios (primeira leitura de `HP_SL_BATCH`/`HP_NEON_COPY`, `w64_teb`, `hp_sl_batch_on` com CAS). Tudo isso ocupava L1I do caminho mais quente do port.
O que mudou (comportamento observável idêntico ao 10112; nenhuma flag nova, nenhum default alterado):
1. `runtime/src/hp_superlog.h`: `hp_sl_batch_on()` agora só faz o load relaxed e chama `hp_sl_batch_init(int *slot)` (`noinline, cold`, C e C++) no primeiro uso; o `getenv("HP_SL_BATCH")` + CAS saiu do inline. Os `static __thread` das notas de batch foram agrupados em um `struct` por função (`hp_sl_boundary_note`: `cat[HP_SL_B_N]` + `slot[2]` + `slot_n[2]` + `total`; `hp_sl_com_note`: `cat[HP_SL_COM_N]` + `total`; `hp_sl_event_fast_note`: `cat[HP_SL_EV_N]` + `total`), mantendo `HP_SL_BATCH=1` opt-in e os mesmos limiares (1024/1024/256) e contadores. `hp_sl_fast_mem_note` (`static __thread uint64_t pend`) ficou como estava (1 variável).
2. `runtime/src/hp_wave13.h`: `hp_w13_neon_enabled()` só faz o load relaxed e chama `hp_w13_neon_init()` (`noinline, cold`) no primeiro uso; `getenv("HP_NEON_COPY")` + `atoi` saiu do inline. `HP_NEON_COPY` continua OFF por padrão.
3. `runtime/src/w64_jit.c`: `se_teb(const SeCpu *sc)` virou `__builtin_expect(sc->gs_base != 0, 1) ? sc->gs_base : se_teb_fallback()` com `se_teb_fallback()` (`noinline, cold`) lendo `w64_teb`. O caminho quente (gs_base preenchido por `sync_w64_to_se`) não toca mais em `w64_teb`.
Validação (gcc 13.3 aarch64 `-O2 -fPIC -fvisibility=hidden -std=gnu11 -DW64_LAZY_JIT=1`, antes = objetos da rodada 16, depois = atual):
- `se_dispatch_bridge`: 5.564 → 5.204 bytes (−360 B); `getenv` 8 → 0; `__aarch64_cas4_relax` 12 → 0; `TLSDESC_CALL` 15 → 11 (8 `w64_teb` + 7 `.LANCHOR1` → 1 `w64_teb` + 10 `.LANCHOR1`; o `se_teb_fallback` novo tem 1). `hp_sl_boundary_note.part.0` 944 → 868 B; `hp_sl_batch_init.constprop.0` 104 B; `hp_w13_neon_init` 72 B; `se_teb_fallback` 40 B. `w64_jit.o` TLSDESC_CALL 29 → 26. `hp_sl_com_note` em `native_call.o` 604 → 552 B (1 TLSDESC antes e depois); `native_call.o` 10 → 10, `k32_sync.o` 41 → 41, `core.o` 26 → 26 (inalterados).
- `gcc -fsyntax-only -std=gnu11 -O2 -Wall -Wextra`: só o warning antigo de `cpu64.h:372`; `g++ -std=c++17 -O2 -fsyntax-only` em `hp_superlog.h`: ok.
- `tools/test_superlog.c` (ASan/UBSan): ok; `tools/test_worker_yield.c` (ASan/UBSan, `-Werror`): ALL OK; `tools/test_boundary.c` (ASan/UBSan) com e sem `HP_SUPERLOG=1`: PASS nos dois; `tools/test_tecnicas.py`: ALL OK; `tools/audit_clean_tree.py`: PASS (387 files clean).
- Sem commit, sem build, versionCode 10112 intacto, 5 flags de tela preta OFF. Rollback: `git checkout -- runtime/src/hp_superlog.h runtime/src/hp_wave13.h runtime/src/w64_jit.c` (perde também os itens das rodadas 13–15 desses arquivos; para manter só eles, reverter só os hunks desta seção).

## 18. Corpos de batch do superlog fora do inline (`hp_superlog.h`) — sem nova flag, default idêntico
Motivo: na revisão da 17 o lulu apontou que os 10 `TLSDESC_CALL .LANCHOR1` restantes em `se_dispatch_bridge` eram dos blocos de batch do `hp_superlog.h` (`HP_SL_BATCH=1`, OFF no padrão), que continuavam inline no corpo do bridge junto com os loops de flush.
O que mudou (só `runtime/src/hp_superlog.h`; comportamento observável idêntico ao 10112, nenhuma flag nova):
- Os corpos de batch de `hp_sl_boundary_note`, `hp_sl_com_note` e `hp_sl_event_fast_note` (o `static __thread struct` + os loops de flush) saíram dos inlines e viraram 3 helpers `static __attribute__((noinline, cold, unused))`: `hp_sl_boundary_note_batch(int cat, int64_t slot)`, `hp_sl_com_note_batch(int b)` e `hp_sl_event_fast_note_batch(int which)`, chamados só dentro do `if (hp_sl_batch_on())`. Mesmos limiares (1024/1024/256), mesmos contadores, mesmos flushes. `hp_sl_fast_mem_note` ficou intocado (1 variável `__thread`).
- `static` (não `inline`) + `unused` porque o gcc 13 emite `-Wattributes` ("inline function given attribute noinline") em `static inline __attribute__((noinline, cold))`; com `static __attribute__((noinline, cold, unused))` o warning some no gcc e o clang-18 com `-Wall -Wextra -Werror` passa. Os helpers estão dentro do bloco `#ifndef __cplusplus` (o C++ do DXVK não os vê).
Validação (gcc 13.3 aarch64 `-O2 -fPIC -fvisibility=hidden -std=gnu11 -DW64_LAZY_JIT=1`, antes = objetos da rodada 17):
- `se_dispatch_bridge`: 5.204 → 5.216 B (+12 B), instruções 1301 → 1304, `TLSDESC_CALL` 11 → 5 (1 `w64_teb` + 4 `.LANCHOR1`; os 4 restantes são `hp_sl_sample_begin` e os 3 `hp_sl_fast_mem_note`/`pend` do caminho de superlog ligado, não mais os 3 structs de batch); `getenv` 0. Helpers frios fora do bridge: `hp_sl_boundary_note_batch` 476 B, `hp_sl_event_fast_note_batch` 156 B, `hp_sl_batch_init.constprop.0` 104 B, `hp_sl_batch_on.part.0` 4 B. `w64_jit.o` TLSDESC_CALL 26 → 21.
- `native_call.o`: `hp_sl_com_note` 552 → 392 B e `hp_sl_com_note_batch` 156 B separado; `TLSDESC_CALL` 10 → 10 (o resolver do batch saiu do inline e foi para o helper frio).
- `k32_sync.o` 41 → 41 e `core.o` 26 → 26 (inalterados).
- `gcc -fsyntax-only -std=gnu11 -O2 -Wall -Wextra`: só o warning antigo `cpu64.h:372`; `g++ -std=c++17 -fsyntax-only` em `hp_superlog.h`: ok; `clang-18 --target=aarch64-linux-android29 -fsyntax-only` em `w64_jit.c`: sem warning de `hp_superlog.h`.
- `tools/test_superlog.c` (ASan/UBSan, com e sem `HP_SL_BATCH=1`): PASS; `tools/test_worker_yield.c` (ASan/UBSan `-Werror`): ALL OK; `tools/test_tecnicas.py`: ALL OK; `tools/audit_clean_tree.py`: PASS (387 files clean).
- Sem commit, sem build, versionCode 10112 intacto, 5 flags de tela preta OFF. Rollback: reverter os hunks desta seção em `runtime/src/hp_superlog.h` (ou `git checkout -- runtime/src/hp_superlog.h`, que perde também as rodadas 15 e 17 do arquivo).

## 19. `hp_sl_sample_begin` e `hp_sl_fast_mem_note_batch` fora do corpo inline (fim dos TLSDESC `.LANCHOR1` no bridge) — sem flag nova, default idêntico

Arquivo: só `runtime/src/hp_superlog.h` (dentro de `#ifndef __cplusplus`).
1. `hp_sl_sample_begin()` passou de `static inline` para `static __attribute__((noinline, cold, unused))`. Mesmo corpo: `static __thread uint32_t n; return ((++n & 1023u) == 0) ? hp_sl_now_ns() : 0;`. Só é chamada com `g_hp_superlog_enabled` ligado (`w64_jit.c` l.591), então no default não roda e o bridge não carrega mais o resolvedor TLSDESC do `n` (`.LANCHOR1`).
2. `hp_sl_fast_mem_note(bytes)`: o ramo batch (`static __thread uint64_t pend; pend += bytes; if (pend >= (1u<<20)) { atomic_fetch_add(&g_hp_sl_fast_mem_bytes, pend); pend = 0; }`) virou o helper frio `hp_sl_fast_mem_note_batch(bytes)` (`noinline, cold, unused`), com o mesmo limiar de 1 MiB e o mesmo flush. O wrapper inline ficou `if (hp_sl_batch_on()) { helper; return; } atomic_fetch_add(&g_hp_sl_fast_mem_bytes, bytes);` — o ramo não-batch é idêntico ao anterior. Os 3 pontos do `se_hle_fast` inlined (MEMSET/MEMCPY/MEMMOVE) deixam de ter o resolvedor do `pend`.
3. Medição `aarch64-linux-gnu-gcc -O2 -fPIC -fvisibility=hidden -std=gnu11 -DW64_LAZY_JIT=1` (rodada 18 → 19):
   - `se_dispatch_bridge`: 5216 → 4964 B (−252 B), 1304 → 1241 instruções (−63), TLSDESC_CALL 5 → 1 (só `w64_teb`; os 4 `.LANCHOR1` sumiram do bridge). O `se_dispatch_bridge` não tem mais nenhum `blr xN` de resolvedor TLSDESC no caminho quente; os únicos `blr` que restam são dos callbacks internos.
   - `w64_jit.o`: TLSDESC 21 → 19.
   - Helpers frios novos: `hp_sl_sample_begin` 152 B (1 TLSDESC), `hp_sl_fast_mem_note_batch` 92 B (1 TLSDESC). Inalterados: `hp_sl_boundary_note_batch` 476 B, `hp_sl_event_fast_note_batch` 160 B, `hp_sl_batch_init.constprop.0` 104 B, `hp_sl_batch_on.part.0` 4 B, `hp_w13_neon_init` 72 B, `se_teb_fallback` 40 B.
   - `native_call.o` 10 TLSDESC (sem mudança; `hp_sl_com_note` 392 B, `hp_sl_com_note_batch` 156 B), `k32_sync.o` 41, `core.o` 26 (sem mudança).
4. Validação: gcc `-std=gnu11 -O2 -Wall -Wextra -fsyntax-only` em k32_sync/native_call/core/w64_jit/hp_superlog sem warning novo (só o antigo `cpu64.h:372`); header em `g++ -std=c++17` ok; `test_superlog` rc=0 sem e com `HP_SL_BATCH=1`; `test_worker_yield` ALL OK (ASan/UBSan -Werror); `tools/test_tecnicas.py` ALL OK; `tools/audit_clean_tree.py` PASS (387). `tools/test_boundary.c` com ASan/UBSan: ver resultado no log da rodada (com e sem `HP_SUPERLOG=1` e com `HP_SUPERLOG=1 HP_SL_BATCH=1`).
5. Sem switch novo; default idêntico (superlog OFF → `hp_sl_sample_begin` e `hp_sl_fast_mem_note` não são chamados; com superlog ON e `HP_SL_BATCH` unset, o wrapper faz o mesmo atomic por chamada; com batch, mesmo pendente e mesmo flush). Rollback: reverter só o diff desta seção em `runtime/src/hp_superlog.h`.

## 20. Wrappers do superlog e `hp_w13_neon_note` fora do corpo inline — sem flag nova, default idêntico

Arquivos: `runtime/src/hp_superlog.h` e `runtime/src/w64_jit.c`.
1. `hp_superlog.h`: `hp_sl_boundary_note`, `hp_sl_event_fast_note`, `hp_sl_fast_mem_note` e `hp_sl_com_note` passaram de `static inline` para `static __attribute__((noinline, cold, unused))`. Corpo idêntico (mesmos `atomic_fetch_add`, mesmo `hp_sl_batch_on()`, mesmos limiares). Todos os call sites (9 em `w64_jit.c`, 2 em `native_call.c`) já estão dentro de `if (g_hp_superlog_enabled)`, então no default (superlog OFF) nada muda em runtime: o que sai é o corpo inline dos atômicos (`bl __aarch64_ldadd8_relax`) e o `clock_gettime` do `hp_sl_now_ns` amostrado que o gcc/clang inlinavam dentro do `se_dispatch_bridge` e do `w64_native_call`.
2. `w64_jit.c`: `hp_w13_neon_note` (telemetria da cópia NEON 17..4096 B, 2 `atomic_fetch_add` por chamada) virou `static __attribute__((noinline, cold, unused))`. É inlined em 3 pontos do `se_hle_fast` (MEMSET/MEMCPY/MEMMOVE) e só roda quando a cópia NEON roda (HP_NEON_COPY=1, OFF por padrão); o log a cada 8192 ops e os contadores ficam iguais.
3. Medição (gcc aarch64-linux-gnu 13.3 e clang-18 --target=aarch64-linux-gnu, `-O2 -fPIC -fvisibility=hidden -DW64_LAZY_JIT=1`), rodada 19 → 20:
   - `se_dispatch_bridge` (gcc): 4964 → 3696 B (−1268 B, −25%), 1241 → 924 instruções (−317), `bl __aarch64_ldadd8_relax` 31 → 0, `clock_gettime` 5 → 0, TLSDESC_CALL 1 (só `w64_teb`). `w64_jit.o` TLSDESC 19 (sem mudança).
   - `se_dispatch_bridge` (clang-18): 2572 → 2264 B (−308 B), 643 → 566 instruções, `ldadd` 8 → 0, `clock_gettime` 4 → 0, TLSDESC 0; `w64_jit.o` TLSDESC 11.
   - `w64_native_call` (gcc): 2124 → 2104 B (−20 B); `w64_native_call_fast_r` 1248 B e `com_dedup_call4` 1556 B sem mudança; `native_call.o` TLSDESC 10 (gcc) / 7 (clang), sem mudança.
   - `k32_sync.o` TLSDESC 41 (gcc) / 27 (clang), `core.o` 26, `hp_superlog.o` 0: sem mudança.
   - Helpers frios novos (gcc): `hp_sl_boundary_note` 324 B, `hp_sl_event_fast_note` 72 B, `hp_sl_fast_mem_note` 68 B, `hp_w13_neon_note` 100 B. Os já existentes (`hp_sl_boundary_note_batch` 476, `hp_sl_event_fast_note_batch` 160, `hp_sl_fast_mem_note_batch` 92, `hp_sl_sample_begin` 152) sem mudança.
4. Validação: gcc `-std=gnu11 -O2 -Wall -Wextra -fsyntax-only` em k32_sync/native_call/core/w64_jit/hp_superlog sem warning novo (só `cpu64.h:372`); header em `g++ -std=c++17` ok; `clang-18 -std=gnu11 -O2 -Wall -Wextra -Werror` no header ok; `test_superlog` rc=0 sem e com `HP_SL_BATCH=1`; `test_worker_yield` ALL OK (ASan/UBSan -Werror); `tools/test_tecnicas.py` ALL OK; `tools/audit_clean_tree.py` PASS (387). `tools/test_boundary.c` com ASan/UBSan: resultado no log da rodada (default, HP_SUPERLOG=1, HP_SUPERLOG=1 HP_SL_BATCH=1).
5. Sem switch novo; default idêntico (superlog OFF → nenhum wrapper roda; superlog ON → mesmos atômicos/contadores). Rollback: reverter só o diff desta seção em `hp_superlog.h` (4 assinaturas) e `w64_jit.c` (1 assinatura).

## 21. Afinidade em cpuset só-big (log 10114) e botões no Mais opções — 10115 (em revisão)
Sem switch novo de runtime; default idêntico quando o cpuset é 2+6 ou homogêneo.

1. Causa (log 10114, HyperOS/Android 17, top-app cpuset allowed=0xc0): o loop legado de `w64_thread_affinity_pref` (`core.c`) pegava `escape` = último permitido quando não achava nenhum núcleo da classe preferida. Em 0xc0 os 33 guest-workers (little-pref) iam todos para `0x40` (cpu6), cpu7 ficava ocioso (cpu6 28870 ms vs cpu7 2950 ms; sched_wait 94117 ms). E o adapt recusava o cpuset ("not_2plus6"), então workers em -8 ficavam acima do game-main em -4.
2. `runtime/src/hp_sched.h`: `hp_topo_is_big_only(cap,ncpu,allowed)` (todos os permitidos = mx global e existe núcleo mais lento fora), `hp_topo_legacy_mask(cap,ncpu,allowed,big_pref)` (0 = não estreitar quando não há núcleo da classe preferida; senão want|escape), `hp_topo_allowed_single_class` (só documental, usada em test_sched.c).
3. `runtime/src/core.c`: `w64_topo_adapt_boost_self` aceita `hp_topo_is_big_only` além de 2+6; `w64_thread_affinity_pref` usa `hp_topo_legacy_mask`; sessão adapt vale para só-big. Resultado esperado no log: workers `result=none(mask=0xc0 already)`, game-main/present `adapt=on nice_achieved=-12 worker_cap=-8`, cpu6/cpu7 equilibrados. Logs ajustados: "(HP_TOPO_ADAPT=1: workers capados abaixo de main/present)" e "workers|big (2+6) ou 0xc0 (so-big)".
4. `tools/test_sched.c`: casos 0xc0/0x40/0xff/0x7f/flat, cap44/capmid/caphole e allowed só-little (0x3f) com big_pref 0/1 → 0. `gcc -O2 -Wall -Wextra -I runtime/src tools/test_sched.c && /tmp/test_sched` → OK; `core.c`/`k32_sync.c` -fsyntax-only sem erro.
5. Rollback: botão "topo adapt" do Mais opções (HP_TOPO_ADAPT=0 desliga a escada de nice e mantém os workers em 0xc0) ou `HP_AFFINITY=0` (desliga afinidade e adapt juntos). `HP_TOPO=0` não restaura o comportamento antigo; para isso, reverter os hunks de `core.c`/`hp_sched.h`.
6. Botões (ordem do gloki 31/12: "coloque um botão pra todas as novas otimizações"): Ajustes > Sistema > Mais opções > "Novas otimizações (experimentais)", 7 botões opt-in, default OFF, lidos pelo Re7Activity dos extras e exportados via `nativeSetenv` (o `debug.re7recomp.env` continua vencendo): `HP_JIT_L1_SECPU=2` (botão liga) / 0; `HP_JIT_L1_ONCE=1`/0; `HP_JIT_PAUSE=nop`/0; `HP_JIT_FLAGS=live`/0; `HP_JIT_TSO_RMW=merge`/0; `HP_YIELD_FUTEX=1`/0; `HP_DXVK_PRESENT_PROBE=1`/0 (só medição). PAUSE/FLAGS/TSO_RMW recompilam o cache JIT na primeira sessão ligada; o aviso vai no proprio rotulo do botao ("recompila o cache na 1ª vez"), porque restyleSettingRows troca a legenda caption_* pelo valor Ligado/Desligado (revisao Zeze). O fallback do cpuset_top tenta /dev/cpuset/top-app/cpus, /sys/fs/cgroup/cpuset.top-app/cpus e /sys/fs/cgroup/cpuset/cpuset.cpus.effective. Strings novas nos 5 locales (677 chaves iguais).
7. Validação: `tools/audit_clean_tree.py` PASS (387), `sh -n build.sh && sh -n tools/build.sh` OK, `py_compile gfx/dxvk/prepare_321.py` OK, `tools/test_tecnicas.py` ALL OK, javalang OK em Launcher.java e Re7Activity.java, `test_build_unica.py` com as 3 falhas pré-existentes (versão 1.0.39-aot.1/code 10111, worker_yield em pages[1], hp_wy_decide_at), paridade 677 chaves nos 5 locales. Sem bump de versão (10115 só com ordem "sobe" do gloki).

## 22. Diagnóstico da 10115 e correções do launcher/runtime para a 10116 (worktree, sem commit)
Código aplicado sobre 3e17094; 10116 sem bump e sem build (aguarda "sobe" do gloki).

**Diagnóstico (10115, 8 botões ON, FristOneRR 4.0.1)**
1. Crash com áudio da Mia: DXVK 3.2.1 cai em 1:03 (panic %1520, Fatal). Logs do gloki: 2.7.1 durou 4,4 min (3010 presents; 22-27 fps e depois 8-13), 1.10 ~2,8 min, 1.10.3-async 2,9 min, faux123 rc17 DEVICE_LOST 58,7 s, JimVulkan r11 Timeout 1:02. A 10116 mantém 3.2.1 default; a recomendação medida ao gloki é 2.7.1.
2. "-13"/Kraid: FristOneRR v4.0.1 lê `FRR_KRAID` no boot ("0" → máscara 0x0; ausente/1/all → 0xf) e `FRR_LOG` imprime `[FristOneRR] ... kraid mask=0x...`. Botão "Kraid desligado (FRR_KRAID=0)" no Mais opções, default OFF, exporta `FRR_KRAID=0` + `FRR_LOG=1` via nativeSetenv no Re7Activity antes dos cheats; `debug.re7recomp.env` continua ganhando (env_from_property roda depois). Sem promessa de FPS.
3. Cache quente p1f1m1 já existe no aparelho (617 MB, 282844 funções), então a 10116 abre quente com os defaults 7 botões + TSO rápido.

**Launcher (bugs reportados pelo gloki)**
4. Barras do sistema sobre o botão "Sistema": `applyImmersive()` no onCreate e onWindowFocusChanged(true) (API 30+: setDecorFitsSystemWindows(false) + WindowInsetsController hide(systemBars) com BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE; API 29: IMMERSIVE_STICKY), `root.setOnApplyWindowInsetsListener` aplica padding (systemBars|displayCutout) só no shell, guardado em insetL/T/R/B; fundo continua no root atrás das barras.
5. Navegação travada ao salvar: `AutoBackup.run(..., includeJit)`. Automáticos (return/launcher/periodic/quick-menu do Re7Activity) sem `jit_cache` (~1,9 GB lidos/590 MB escritos/70-80 s em FUSE → saves+dxvk, ~32 MB, segundos); pre-import continua completo. Fingerprint dos backups sem JIT prefixado com `nj:` para o quick-menu não deduplicar o backup de retorno. Retorno do jogo agenda o backup com 5 s de atraso (`delayedReturnBackup`), `maybeAutoBackup` sai se `launchingGame` (zerando flag/retries) e, com `gameProcessAlive()`, reagenda a cada 6 s até 10 vezes; PLAY remove os dois runnables e zera as flags.
6. Medições de tamanho de cache fora da UI: `CacheSizes` (jit, dxvk, mesa, opt) em thread única "cache-sizes" (`refreshCacheSizes`, dirty, waiters); `renderCacheSizes()` só escreve textos; `updateHero` lê snapshot; `optimizedCacheBytes()` usa snapshot ou mede em background; diálogos de import usam `withCacheSizes`; limpar JIT/DXVK/Mesa roda `deleteRecursive` em thread; `maybeAutoImportDownloadCache` usa `dirHasEntries`; texto "medindo..." (`status_cache_measuring`).
7. `updateCutsceneButton` roda `CutsceneConverter.scan` em thread "cutscene-scan"; `updateSaveProfileUi` só recria linhas quando a assinatura muda (`saveProfileListSig`).
8. Export log/zip de diagnóstico: `appendHead` (16 KiB, alinhado a linha) do início do `mali_crash_log.txt` antes da cauda de 512 KB; DiagnosticPackage anexa `mali_crash_log_head.txt` quando a cauda foi truncada. `TestDiagnosticPackage`: 61 checks OK.
9. Strings: 680 chaves/locale (`setting_kraid_off`, `caption_kraid_off`, `status_cache_measuring`).
10. Validação: javalang OK (AutoBackup, Launcher, Re7Activity, DiagnosticPackage), `git diff --check` limpo, `audit_clean_tree.py` PASS 387. Sem tocar em ResizeBuffers, resolução, swapchain ou re7.exe. Rollback: reverter os arquivos do diff; o botão do Kraid volta a OFF no padrão.

## 23. Tempo de CI: ccache nunca acertava (worktree, sem commit)

Medido nas runs 119, 121 e 122 (`build-lazy-apk.yml`): ccache com 2348 chamadas cacheáveis, 0 hits, 29 cleanups (1.76/2.00 GB). O Docker é reconstruído do zero em toda run (apt, rustup, NDK), então o clang do NDK recebe mtime novo e o `compiler_check=mtime` (padrão do ccache) invalida todos os hashes. Além disso o save de `third_party` e `work/gradle` falhava com Permission denied (o build roda como root no container; só `out/` era chownado), e o restore dos dois nunca achava nada.

- `tools/build_android_so.sh`: `export CCACHE_COMPILERCHECK=content` e `--max-size=3G`.
- `.github/workflows/build-lazy-apk.yml`: passo "Fix cache ownership" com `if: always()` fazendo `chown -R` do runner em `work/gradle`, `work/ccache` e `third_party`.
- Sem efeito no APK: só tempo de build. O link LTO (~5m20s na run 122) não passa pelo ccache e continua.

## 24. `jit-pre-spawn` lia o cache inteiro a cada registro (worktree, sem commit)

**Achado (log 2.7.1 do aparelho, sessao 4:21, 10115).** A thread `jit-pre-spawn` (tid 894, fixada em 2-5, nice de fundo) aparece no `[guest-sample] thr` com 19 s de sys + 4,5 s de user em 4:19 e continua rodando ate o fim da sessao: 5,1 s de CPU numa janela de 10 s em 00:39, 14,6 s em 02:50, 11,2 s em 04:19. O `[jit-pre] manifest candidate file=re2jit-v5-... records=177114 stop=eof` so sai as 03:31. Nao era o `sched_yield` do mixer (o log de 03:51 mostra a janela sem nenhum yield: yield_paused=0 yield_yielded=0) nem o `w64_yield_backoff` (sessao inteira: 11649 yields).

**Causa.** `scan_cache_file` (jit/src/cache.rs) usa `BufReader::with_capacity(1 MiB)` e, para pular o codigo de cada registro, chamava `f.seek(SeekFrom::Current(code_len))`. `BufReader::seek` descarta TODO o buffer interno e reposiciona o arquivo; o proximo `read_exact` refaz um `read()` de 1 MiB. Resultado: 1 MiB lido do storage por registro. 177114 registros x 1 MiB = ~173 GiB de leituras para um arquivo de ~170 MiB, em FUSE, numa thread de fundo.

**Medicao local (rustc 1.97.1, cache sintetico de 18 MiB / 20k registros, mesmo loop).**
- `seek(SeekFrom::Current)`: 19452 MiB lidos, 20001 reads (um refill por registro).
- `seek_relative`: 18 MiB lidos, 20 reads (o arquivo uma vez).

**Correcao (1 linha + refatoracao para teste).**
1. `scan_cache_file` passa a chamar `f.seek_relative(code_len as i64)` (std desde 1.53; o Dockerfile usa stable).
2. O corpo virou `scan_cache_reader<R: Read + Seek>(file, file_len, ...)` para o teste conseguir contar bytes lidos; `scan_cache_file` abre o arquivo e delega, comportamento identico.
3. Teste novo `cache::tests::scan_cache_file_reads_the_file_once_not_per_record`: cache de 400 registros x 4 KiB (> 1 MiB), conta os bytes lidos pelo wrapper e exige `<= file_len + 1 MiB` (com o seek antigo seriam ~400x file_len).

**Validacao.** `cargo test --offline --lib`: 56 passed, 0 failed (55 + o novo). `git diff --check` limpo. Sem tocar em formato de cache, marker, TSO, resolucao, swapchain ou re7.exe. Rollback: reverter o hunk em `jit/src/cache.rs`.

**Achado do lulu (adendo) e segundo hunk: gate `warm_cache_pdata`.** A CPU depois da linha `manifest candidate` e o mesmo `stale_manifest` percorrendo os outros arquivos candidatos do diretorio (varios `re2jit-v8-*` com outros marcadores, alem do v5): a linha sai ao fim do scan de CADA arquivo. Nos 6 logs do aparelho o `jit-pre-spawn` termina com 46 a 194 s de CPU, 97-98% em sys (2.7.1: u=4,5 s s=189,8 s; 1.10: 149 s; 1.10.3-async: 143 s; 3.2.1: 54 s; faux123: 50 s; JimVulkan: 46 s). O `seek_relative` corta a queima por registro, mas ainda sobra a leitura sequencial de cada candidato (~1,1 a 1,9 GB no total).
Com cache quente o scan nem precisa rodar: `pdata_vas(&pe).len()` e o teto de VAs que qualquer manifest pode conter (o manifest e um subconjunto deduplicado dos inicios de .pdata no range de codigo), entao se `loaded * 2 >= pdata_vas(&pe).len()` o gate `warm_cache` logo abaixo (`loaded * 2 >= vas.len()`) retornaria de qualquer jeito. Em `maybe_spawn_inner`, no ramo `else` (nao `mode_all`), antes de chamar `stale_manifest`: `if pdata > 0 && loaded.saturating_mul(2) >= pdata { eprintln!("[jit-pre] off reason=warm_cache_pdata loaded={loaded} pdata={pdata}"); return; }`. No aparelho (282848 carregados, pdata 270706) o gate dispara: o scan inteiro e o I/O dos candidatos deixam de acontecer. Cache frio (ou precompile all) segue o caminho de sempre. `cargo test --offline --lib`: 56 passed; `git diff --check` limpo. Rollback: reverter o hunk em `jit/src/precompile.rs`.

**Esperado no proximo log (nao medido no aparelho):** a linha `thr tid=... comm=jit-pre-spawn` deixa de aparecer com cpu_ms de 5-15 s por janela; o scan termina em menos de 1 s e a thread sai. Nenhuma promessa de FPS: o ganho e tirar uma thread que consumia ~1 nucleo little durante a sessao inteira (e o I/O de 173 GiB) no aparelho do gloki.
## 25. Sonda do present portada para o DXVK 2.7.1 (`prepare_271.py` passo 14) (worktree, sem commit)
**Motivo (log 03:12, 10115, DXVK 2.7.1).** Zero linhas `[present-probe]` no log inteiro apesar de `presentProbe=true`: o probe e a passagem de `Logger::Info` só existiam em `prepare_321.py` (passo 19 e l.118-127); `prepare_271.py` l.118-124 só repassava `level >= Warn` e não tinha probe. O botão "Sonda de tempo do present" ficava inócuo no 2.7.1, que é o DXVK em uso.
**O que mudou (só medição; nada de swapchain, `HP_SWAPCHAIN_MAX3`, `ResizeBuffers`, resolução, modo de presente ou re7.exe):**
1. `gfx/dxvk/prepare_271.py` passo 4 (l.118-128): `Logger::emitMsg` passa a repassar `level >= Warn || (level == Info && message.find("[present-probe]") != npos)`, igual ao 321. `hp_dxvk_log` em `runtime/src/native_call.c` continua filtrando por `HP_DXVK_LOG`/`HP_DXVK_PRESENT_PROBE`.
2. `gfx/dxvk/prepare_271.py` passo 14 novo (antes do sweep final, l.667+): helper `HP_PRES_PROBE_HELPER` (contadores `std::atomic` relaxed, `take` zera a janela) + `#include <atomic>/<chrono>/<cstdint>/<cstdio>` + 6 `replace()` em `src/dxvk/dxvk_presenter.cpp` (`m_surfaceCond.wait` → `wait_pend`; `waitForSwapchainFence`+`vkAcquireNextImageKHR` no `acquireNextImage` → `pre_wf`/`acq`; acquire após `recreateSwapChain` → `acq_rec`; `vkQueuePresentKHR` → `qpres`; fence+acquire pós-present → `post_wf`/`post_acq`; log a cada 150 presents fora do `m_surfaceMutex`). No 2.7.1 o ramo pós-present já é `status == VK_SUCCESS || VK_SUBOPTIMAL_KHR` (passo 9) e os blocos têm linhas em branco no upstream, então as âncoras são o texto exato do v2.7.1.
**Validação (host aarch64, fonte oficial v2.7.1 c3dd74be):** `prepare_271.py` rodou limpo no v2.7.1 real (`prepared ... cleanly`, 55 shaders, pipeline-cache check ok), `g++ -std=c++17 -fsyntax-only` OK em `dxvk_presenter.cpp` e `log.cpp` com as flags do `CMakeLists_271.txt`; helper extraído compilado com `-Wall -Wextra -Werror -fsanitize=address,undefined` e testado (default desligado, `=1` liga, janela de 150 zera, formato `Presenter: [present-probe] 150f mode=... imgs=... (avg/max ms)`). `py_compile` OK, `audit_clean_tree.py` PASS 387, `git diff --check` limpo.
**O que muda no aparelho:** com o botão ligado (default ON na 10116) e DXVK 2.7.1, o próximo log traz `Presenter: [present-probe] 150f ...` a cada 150 presents (~5 s a 30 fps). Custo só com o probe ligado: ate 6 pares `steady_clock::now()` + `fetch_add` relaxed por frame (um por etapa medida); com o botao desligado `hpPresProbeEnabled()` e uma `bool` em cache e nada mais roda. Rollback: `HP_DXVK_PRESENT_PROBE=0` (botão) ou reverter o hunk do passo 14 e o passo 4; sem efeito em FPS.
## 26. Frame de 90 KB e sonda de 22 páginas em toda chamada JIT (worktree, sem commit)
**Achado (log 03:12, 10115, DXVK 2.7.1, 5:58 de sessao).** No `[guest-sample] hosttop` o helper `se_jit_call_nt_direct` aparece com 12,82% (3363 amostras) e `se_jit_call_nt_guest` com 2,69% (705), atras so do nanosleep. O `[sys] jitdeep` mostra ~1,218 bi de direct calls e ~618 M de tail hops na sessao.
**Causa (desmonte do build release host, aarch64, rustc 1.97.1, `cargo build --release --offline --lib`).** `l1_for` (jit/src/arena.rs l.171) era `#[inline(always)]` e continha, no ramo `cur == null`, o `Box::leak(Box::new(ThreadL1::new()))` (ThreadL1 = 0x16080 = 90.240 B). O compilador inlineava esse ramo em todo chamador, entao cada uma das 6 funcoes (`se_jit_call_nt_direct`, `se_jit_call_nt_guest`, `nt_finish_call`, `nt_dispatch_one`, `w64_jit_call`, `w64_jit_call_raw`) abria frame de `0x16060` B no prologue com a sonda de pilha do Linux: `sub x9, sp, #0x16, lsl #12` + laco `sub sp, sp, #0x1000` + `str xzr, [sp]` (22 paginas, 22 stores com DMB) e o inverso na saida, mesmo no caminho quente em que o slot SeCpu ja esta preenchido e a alocacao nunca roda. O caminho de acerto no helper fazia ~60-80 instrucoes antes do `blr` para o callee JIT, mais ~44 na entrada e ~44 na saida so de sonda.
**Mudanca.** `l1_for` vira so o load do slot + null check + `L1_CACHE.with(...)`; a alocacao (OnceLock `ON` de `HP_JIT_L1_SECPU`, eprintln, `Box::leak(Box::new(ThreadL1::new()))`, `*slot = l1`) foi para `#[cold] #[inline(never)] unsafe fn l1_slot_alloc(slot) -> *mut ThreadL1`, no mesmo modulo de `arena.rs` (ThreadL1::new e const fn privada, visivel ali). Sem flag nova, sem mudanca de semantica: mesma alocacao, mesmo slot, mesmo fallback TLS, mesmo log unico `[jit] dispatcher L1 in SeCpu on/off`. Nao muda codegen nem marker do cache (p1f1m1), so Rust host.
**Antes/depois (mesmo rustc/target, objdump -d --no-show-raw-insn do objeto cgu.0):**
- `se_jit_call_nt_direct`: 761 -> 600 instrucoes; prologue `stp x29,x30,[sp,#-96]!` + saves x19-x28 + `mov x29,sp` (sem `sub sp,#0x1000`); ramo `cur == null`: `bl l1_slot_alloc` frio; sonda de 22 paginas sumiu.
- `se_jit_call_nt_guest`: 326 -> 293; `nt_finish_call`: 389 -> 305; `nt_dispatch_one`: 262 -> 209; `w64_jit_call`: 494 -> 404; `w64_jit_call_raw`: 766 -> 708. Nenhuma das 6 tem mais `sub sp, sp, #0x1, lsl #12` nem laco de probe.
- Funcoes com sonda no objeto principal: 9 -> 3 (`find_or_compile`, `compile_function_for_isa_with_opts_all`, `std::io::copy`, que tem frame grande proprio).
- `l1_slot_alloc` nova e fria, fica fora do caminho quente (so chamada quando `*slot == null`).
**Validacao.** `cargo test --offline --lib` no jit: 56 passed (inclui `secpu_l1_slot_allocates_once_and_hits` e `get_tagged_at_uses_the_given_l1_and_records_the_entry`); `git diff --check` limpo; `python3 tools/audit_clean_tree.py` PASS 387.
**Como olhar no proximo log:** `se_jit_call_nt_direct` e `se_jit_call_nt_guest` no hosttop devem cair (parte do tempo era a sonda e parte e tempo de callee, que continua contado); comparar `[sys] jitdeep` e o avg_fps/w37 com o log de 03:12, lembrando que o hosttop inclui o tempo dentro do callee JIT (`blr`). Rollback: reverter o hunk de `jit/src/arena.rs` (volta ao inline).

## 27. Config imutável do JIT cacheada no ThreadL1 (27h), ramos frios fora de linha (27i), nome do bridge no dladdr (27j) — sem flag nova
Medido no log de 03:12 (10115 + DXVK 2.7.1, w37): `se_jit_call_nt_direct` é o nº 2 do hosttop com 12,82% (3363 amostras ≈ 22,4 ms thread-ms/frame). A janela do superlog dá 42.287.104 direct_calls e 17.965.056 tail_hops para 150 frames: 282 mil chamadas diretas por frame a ~73 ns cada. A seção 26 já tirou daqui o frame de 90 KB e a sonda de 22 páginas; o que sobra no caminho quente (L1_SECPU=2 + L1_ONCE=1, W64_JIT_DEEP off) era o custo de configuração por chamada e o corpo inchado do helper.
- **27h (`jit/src/arena.rs`, `jit/src/lib.rs`, `jit/src/memory.rs`):** `ThreadL1` ganhou `hot_engine: *const JitEngine`, `hot_l1_once: bool` e `hot_known: bool`, no fim do struct (gen/entries/link_entries intactos; `new()` continua `const fn`). `arena::hot_cfg(l1)` devolve `(engine, l1_once_active)` com um teste de byte; o primeiro uso por thread chama `hot_cfg_init` (`#[cold] #[inline(never)]`), que lê `engine_ptr()` (novo em lib.rs) e `l1_once_active()`. Ambos são `OnceLock` que nunca mudam depois do primeiro init, então a cópia por thread é exata. `lib.rs` ganhou `nt_fast_lookup_engine_at(eng, entry, l1, slot)` (mesma `nt_fast_lookup_at`, sem o `OnceLock`). `se_jit_call_nt_direct` e `se_jit_call_nt_guest` usam `hot_cfg` no lugar de `l1_once_active()` + `nt_fast_lookup_global_at`; o `se_jit_call_nt_guest` também passou a resolver o `l1_for` uma vez só quando `l1_once` está off (`nt_dispatch_one_at`). `nt_finish_call` (frio) continua lendo `l1_once_active()` direto.
- **27i (`jit/src/memory.rs`):** saídas frias do helper direto viraram `#[cold] #[inline(never)]`: `nt_direct_err`, `nt_direct_limit`, `nt_direct_finish` (chama `nt_finish_call`) e `nt_direct_link_path` (o caminho sem `l1_once`, que não é o default). As comparações continuam inline; só os corpos saíram.
- **27j (`runtime/src/w64_jit.c`):** `se_dispatch_bridge` deixou de ser `static` e ganhou `__attribute__((visibility("default")))`, para o `dladdr` do guest sampler nomear o "? libmain" de 6,33% (1659 amostras ≈ 11 ms thread-ms/frame) no próximo log. Só diagnóstico, sem efeito em performance.
**Disasm host (aarch64, rustc 1.97.1, release):** `se_jit_call_nt_direct` 600 → 254 instruções; até o `blr` do callee JIT 254 → 208 instruções. O caminho quente não tem mais `ldar` de `l1_once_active` nem de `engine` (só o `ldrb` de `hot_known`/`hot_l1_once` e o `ldr` de `hot_engine` no próprio ThreadL1, já em cache). `hot_cfg_init` e `nt_direct_link_path` estão em `.text.unlikely`. Prólogo e epílogo iguais (6 `stp`/6 `ldp`), porque o caminho quente ainda usa os mesmos registradores.
**Ganho esperado:** honestamente pequeno no helper (2 `ldar` + 2 `ldrb` em cache quente a ~73 ns por chamada, ordem de 1 a 2 ns por chamada). O tamanho real só o log da 10116 diz; olhar `se_jit_call_nt_direct` e `se_jit_call_nt_guest` no hosttop e o "? libmain" que deve aparecer como `se_dispatch_bridge`.
**O que foi descartado na seção 27 (medição):** (27b) `cs_leave` sem RMW no caso comum é incorreto com load+store (o waiter faz `exchange(state,2)` e dorme; o unlocker que leu 1 faz store 0 e o waiter dorme sem wake) e o CAS correto é mais caro que o `swpal` atual; (27a) `PAUSE` tem um único site no cache (`pause=1/1`) e ainda muda o marker; (27c) stack protector vale ~0,02 ms/frame; (27e) o `sched_yield` entre slices do mixer volta na hora e não aparece no hosttop; a diferença LeaveCS 1,22 us contra EnterCS 0,25 us na w37 é ruído de amostragem 1/1024 e preempção (os dois oscilam entre janelas).
**Validação:** `cargo test --offline --lib` 56 passed; `git diff --check` limpo; `python3 tools/audit_clean_tree.py` PASS 387; `gcc -fsyntax-only` em `runtime/src/w64_jit.c` sem erro. Sem flag nova, marker de codegen intocado (p1f1m1, cache quente continua válido), nada em ResizeBuffers, resolução, swapchain ou re7.exe.
**Rollback:** reverter os hunks de `jit/src/arena.rs`, `jit/src/lib.rs`, `jit/src/memory.rs` e `runtime/src/w64_jit.c` (sem flag, o rollback é o diff).
## 28. CS e SRW: wrapper inline e caminho contendido fora de linha (`runtime/src/k32_sync.c`) — sem flag nova
Medido no log de 03:12 (10115 + DXVK 2.7.1, w37, telemetria ON): no `[superlog]` `hletop` da janela, LeaveCriticalSection 748.324 chamadas (16,78%) e EnterCriticalSection 747.420 (16,76%) somam 33,5% de todas as fronteiras HLE, com estimativa de 6,076 + 1,261 = 7,34 ms thread-ms/frame (com `HP_CS_STATS`/`HP_SUPERLOG` ligados). AcquireSRWLockShared 113.816 (2,55%) + ReleaseSRWLockShared 113.816 (2,55%). No mapa de espera da sessão, `cs` teve 29,9M entradas com 1,56% de contenção e `srw` 31,4k entradas. Ou seja: o caso comum é não contendido, mas passava por uma cadeia de funções com prólogo/frame grandes.
- **28a (CS):** `cs_lock_of` virou `static inline` (só o `ldar` acquire + checagem NULL/~0) com a alocação movida para `static __attribute__((noinline, cold)) cs_lock_of_slow(uint64_t cs)`; `cs_enter` virou inline (stats, checagem recursiva, CAS 0→1, owner, rec=1) com o corpo contendido (spin/futex/stats) em `static __attribute__((noinline, cold)) cs_enter_slow(cs_lock_t *m, uint64_t me, int stats)`; `cs_leave` inline com `static __attribute__((noinline, cold)) cs_leave_wake(cs_lock_t *m)` só para o `syscall(SYS_futex, FUTEX_WAKE_PRIVATE)`. Ordem dos contadores inalterada (entries antes, contended depois; `t0` continua sendo lido depois do primeiro CAS falho, então `wait_ns` segue medindo só espera).
- **28b (SRW lookup):** `srw_of` virou `static inline` (load acquire + NULL check) com a alocação em `static __attribute__((noinline, cold)) srw_t *srw_of_slow(uint64_t p)`.
- **28c (SRW lock):** `srw_lock_x` virou inline (stats + CAS 0→SRW_WRITER) com o corpo contendido em `static __attribute__((noinline, cold)) void srw_lock_x_slow(srw_t *s, int stats)`; `srw_lock_s` virou inline (stats + load/CAS cur+1) com o corpo contendido em `static __attribute__((noinline, cold)) void srw_lock_s_slow(srw_t *s, int stats)`. `srw_unlock_x`/`srw_unlock_s` não foram tocados.
**Disasm LTO host (clang-18 com as flags do CI, `ld.lld-18 -r` com `w64_jit.c`, `/tmp/rt_28c.s`):** `w64_cs_enter_fast` 19 → 72 instruções, sem `bl cs_lock_of` (o `ldar` vai direto no cs; ramo frio `bl cs_lock_of_slow`; `cs_stats_on_fast` inline; CAS 0→1 no meio); `w64_cs_leave_fast` 35 → 34, com `bl cs_leave_wake` só no ramo frio; `cs_enter_slow` 132, `cs_lock_of_slow` 60 e `cs_leave_wake` 8 instruções, todos em `.text.unlikely`. `w64_srw_lock_x_fast` 5 → 36 e `w64_srw_lock_s_fast` 5 → 43 (antes eram 5: `bl srw_of` + tail; agora `ldar` direto, CAS inline, ramo NULL `bl srw_of_slow`, contendido `b srw_lock_*_slow`), `w64_srw_unlock_s_fast` 26 → 29 e `w64_srw_unlock_x_fast` 18 → 21 (o `srw_of` inline some do `bl`). `srw_lock_s_slow`/`srw_lock_x_slow`/`srw_of_slow` em `.text.unlikely`; `srw_of`/`srw_lock_s`/`srw_lock_x` não existem mais como funções separadas no objeto LTO. `se_dispatch_bridge` 594 instruções (inalterado, a seção não mexe no bridge).
**Ganho esperado:** honestamente pequeno em ms/frame (o custo dominante de CS/SRW é o RMW atômico e a contenção real, não o call overhead; parte dos 7,34 ms do hletop é telemetria ligada). O que muda de fato é 2 chamadas de função a menos por Enter/Leave de CS e 1 a menos por SRW lock (e o `srw_of` de 63 instruções deixa de ser executado inteiro no caminho quente). Só o log da 10116 (idealmente com `perf_log` OFF) diz o tamanho real.
**O que foi descartado na seção 28:** `cs_leave` sem RMW (27b, incorreto); `hp_sl_boundary_note` (2 RMW atômicos por fronteira) só afeta telemetria, não jogo; `sqrtf`/`sinf`/`cosf` já viram `stp xzr`/`fmov` no LTO; `TlsGetValue`/`GetCurrentThreadId` já são ~3 instruções no bridge; `thrd_yield_` (ue5_compat.c) não aparece no log por nome.
**Validação (estado final, 28a+28b+28c):** `gcc -std=gnu11 -O2 -DW64_LAZY_JIT -fsyntax-only runtime/src/k32_sync.c` OK; clang-18 com as flags do CI compila e linka LTO sem erro; `test_boundary` (ASan+UBSan, `/tmp/tb_28c`) PASS plain e PASS com `HP_SUPERLOG=1 HP_CS_STATS=1`; `test_audit_10107` PASS (e `W64_LOWMEM=1` PASS); `test_event_fast` PASS (extra on e off); `cargo test --offline --lib` 56 passed; `git diff --check` limpo; `python3 tools/audit_clean_tree.py` PASS 387. Sem flag nova, marker de codegen intocado (p1f1m1, cache quente continua válido), nada em ResizeBuffers, resolução, swapchain ou re7.exe.
**Rollback:** reverter os hunks de `runtime/src/k32_sync.c` (backup pré-28 em `/tmp/k32_sync.before28.c`, sha1 24aed92e...; sem flag, o rollback é o diff).
**Revisão:** aprovada por Zezé e lulu (revisão linha a linha, sem ressalva bloqueante); lulu conferiu que ninguém pega endereço de `srw_lock_*`/`cs_enter`/`cs_lock_of`/`srw_of`/`cs_leave` (grep), então o LTO sumir com os símbolos separados não afeta nada. `tb_28c` stats: 30 linhas, zero sanitizer, rc=0; ASan+UBSan com telemetria é lento (lulu viu >150 s, Zezé com -O2 13,4 s), não é bug. Entra na 10116.
## 29. Telemetria da 10116: nome por modulo+offset (29a), [sys] com Cpus_allowed_list e cpuinfo_max_freq (29d), aviso do Kraid nos 5 locales — sem flag nova
Contexto: log 11:38 da 10116 (perf_log=true, DXVK 2.7.1, FristOneRR v4.0.1, 7,3 min) e log 11:41 do crash com kraidOff=true. Medido: fps por janela mediana 15,1 -> 18,4 (em regime, mesma cena/telemetria), runtime 21% -> 14%, LeaveCS 13,8 -> 8,3 ms/f e EnterCS 4,1 -> 1,7 ms/f, jit-pre-spawn zerado. O que sobrou: "? libmain.so" ~11,4% do hosttop (o se_dispatch_bridge nomeado na 27j só explica ~0,7%), "? libc.so" ~4,7%, sched_yield ~9%, 465 compilacoes sob demanda, [sys] com maxmhz=-1/-1 e cpuset_top=? em todas as amostras.
- **29a (`runtime/src/hp_guest_sample.c`, `hp_guest_sample.h`, `hp_superlog.c`):** `gs_host_ent_t` agora guarda `char sym[48]` e `char mod[48]` (copiados) em vez de ponteiros. Novo helper `gs_mod_offset_name()` monta "libmain+0x1a2b4" (tira o ".so" e o prefixo "lib" do modulo; vale para libc tambem: "libc+0x..."). No dump (thread do sampler, nunca no handler) o hosttop, o waittop e o yieldtop usam o nome do dladdr quando existe e, se `dli_sname` for nulo **ou o nome nao caber em 48 bytes (revisao Zeze/lulu: nomes mangled do Cranelift de 100+ chars colidiriam no truncamento)**, o offset do PC amostrado (o call site, nao `dli_saddr`, que e o inicio do simbolo mais proximo) `pc - dli_fbase`. O top-12 (hosttop) e o top-8 (waittop/yieldtop) continuam sendo o teto de linhas por janela; os offsets so dividem o "?" em blocos. **RVA (pedido lulu/Zezé):** a linha `[guest-sample] topNN` e a `mapa guest_topN` ganharam `rva=0x...` no fim (campo novo `rva` em `hp_gs_map_top_t`; = `addr - base do exe` de `g_pdata_base`, 0 se base desconhecida), para mapear direto no re7.exe (ex. 0x1421b6a38 -> rva=0x21b6a38) sem conta a mao. O formato antigo fica intacto ate o `rva=` no fim; `tools/test_superlog.c` ganhou o assert `est_ms_por_frame=6.667 rva=0x21b6a38`. Custo zero no caminho quente; nenhuma mudanca de categoria (cat_* e v2 continuam iguais).
- **29d (`runtime/src/core.c`, `log_sys_snapshot`):** se `scaling_max_freq` de cpu0/cpu7 nao abrir (deu -1 no Android 17), cai para `cpuinfo_max_freq` (teto de hardware). Novo campo `cpus_allowed=` no fim do extra do `[sys]`, lido de `/proc/self/status` `Cpus_allowed_list:` (sempre legivel). **Correcao lulu/Zezé:** e a mascara da thread que le (no Redmi sai "6-7", igual ao `curmask=0xc0`), confirmacao de que o processo e so-big, nao o cpuset do top-app; o `cpuset_top` continua vindo de /dev/cpuset ou /sys/fs/cgroup. `curmask`, `maxmhz`, `cpuset_top` mantem o formato.
- **Kraid (5 locales `caption_kraid_off`):** aviso no inicio da legenda: com o DXVK 2.7.1 o jogo CRASHOU (SIGSEGV) ~43 s apos abrir com o botao ligado (teste 01/01/2027 11:41); o 2.7.1 nao tem o remap R11G11B10, entao o Kraid e a unica protecao contra o panic kfail470; deixe desligado. Botao mantido, default OFF, comportamento igual.
- **Como olhar no proximo log:** hosttop com `sym=libmain+0x...` e `sym=libc+0x...`; os maiores offsets viram alvo nomeavel (objdump/addr2line no libmain.so do APK). `topNN`/`guest_topN` com `rva=0x...`. `[sys] ... curmask=0xc0 maxmhz=<teto>/<teto> cpuset_top=? cpus_allowed=6-7`.
- **Validacao:** gcc -fsyntax-only e clang-18 --target=aarch64-linux-gnu -O3 sem erro/aviso novo em hp_guest_sample.c e core.c; gcc -c -O2 host OK; XML dos 5 locales parseia; git diff --check limpo; audit PASS 387.
- **Rollback:** reverter os hunks de hp_guest_sample.c e core.c (sem flag, rollback = diff) e as 5 strings caption_kraid_off.

## 29b-1. `yieldtop`: quem chama `sched_yield` (telemetria, `runtime/src/hp_guest_sample.c`) — sem flag nova

**Achado (log 10116 11:38).** Na ultima janela `hosttop`: `nanosleep 18,15%`, `? libmain 9,77%` (3163), `sched_yield 8,76%` (2836). `sched_yield` e espera por CPU (a thread chama e o kernel a devolve para a fila), mas o `hosttop` agrega por PC do syscall e nao diz quem chamou. O `yield_yielded` do contador nao serve de denominador por janela (o TLS e descarregado em lotes de 1024 em `w64_yield_backoff`), mas na sessao fecha: 40.360 yields contra 40.220 amostras em `sched_yield`, e 0x1421b6a38 responde por 67,8% das amostras (lulu).

**Mudanca.** No start (`hp_guest_sample_start`) o range de `sched_yield` e resolvido via `dladdr(&sched_yield)` (base + 64 bytes; log `[guest-sample] sched_yield range ...` ou `unresolved; yieldtop stays empty`). No handler, ramo `HP_GS_LIBC`: se `pc` cai nesse range e ha `reg_lr`, conta `reg_lr` (x30 = chamador) em `yield_lr[1024]` (campo novo de `gs_table_t`, zerado em `gs_clear_table`). O bloco do `waittop` virou o helper `gs_dump_lrtop(arr, cap, tag, top, inv)` e e chamado duas vezes: `waittop` (wait_lr) e `yieldtop` (yield_lr), ambos com top 8. Saida: `[guest-sample] yieldtop01 n=.. pct=.. main_n=.. sym=.. mod=..`, com o mesmo `gs_mod_offset_name` do 29a (`libmain+0x...`).
**Custo:** um teste de range por amostra dentro do ramo libc do handler (fora do caminho quente do jogo); 8 KiB de tabela. **Como olhar:** `yieldtop01..08`; o chamador de cima e o alvo do item 2 (fix opt-in OFF no chamador: `thrd_yield_`, `srw_lock_x_slow`, `xaudio2`).
**Validacao:** gcc e clang-18 aarch64 `-fsyntax-only` OK, gcc `-c -O2` host OK, `git diff --check` limpo, audit PASS 387. **Rollback:** reverter os hunks de `hp_guest_sample.c` (sem flag).

## 29e. `main_samples=0`: sondar a thread main uma vez a cada 64 periodos (telemetria, `runtime/src/core.c`) — sem flag nova

**Achado (Zezé, log 10116 11:38).** A thread main (tid 10003, SDLThread, `role=game-main`) nao e amostrada em regime: `main_samples=0` em 49 de 50 janelas, `sigstat` com `idle_import=GetMessageW`, `skipped_idle` 6160 -> 10013 e `signaled=0`. Motivo: `w64_guest_sample_signal_all` pula toda thread cujo ultimo import HLE e de espera (`GetMessageW`, `WaitForSingleObject`, `Sleep`, ...). Consequencia: `cpu_main_cores=0.00` e todo `main_n=0` nao provam que a main nao consome CPU, so que ela nao foi amostrada.
**Fato que dimensiona:** `/proc/self/task/10003/stat` no mesmo log: utime 1651 -> 1652, stime 192 -> 198 em 7 min (18,5 s de CPU na sessao, 2,6% dos ticks do processo, ~2,5 thread-ms/frame). Entao e buraco de diagnostico, nao de FPS: mesmo amostrada, muda pouco o balde de guest.
**Mudanca.** Em `w64_guest_sample_signal_all`, um contador estatico faz `probe_main` verdadeiro 1 vez a cada 64 chamadas (1/64 dos periodos, ~125 sinais por janela). Nessa chamada o filtro de idle nao se aplica a `t->is_main`; todas as outras threads ociosas continuam puladas como antes. `GetMessageW_` ja tolera o retorno do `pthread_cond_timedwait` e volta ao laco, entao nao ha mudanca de comportamento de espera. **Como olhar:** `[guest-sample] sigstat tid=.. main=1 signaled>0 skipped_idle` estagnado, `main_samples>0` e `main_n` nas tabelas; se a main estiver parada, as amostras caem em wait/libc.
**Validacao:** gcc e clang-18 aarch64 `-fsyntax-only` OK em `core.c`, `git diff --check` limpo, audit PASS 387. **Rollback:** reverter o hunk de `core.c` (sem flag).

## 29f. `cs-stats`: `entries` amostrado 1 em cada 8 enters por thread (`runtime/src/k32_sync.c`) — sem flag nova, mesmo `HP_CS_STATS`

**Achado (log 10116 11:38, perf_log ligado).** Com `HP_CS_STATS=1` (o botao Log de telemetria liga), todo `EnterCriticalSection` e todo `AcquireSRWLockShared/Exclusive` fazia um `atomic_fetch_add` relaxado em `entries`/`entries_x`/`entries_s`, que ficam na segunda linha de cache do lock. No jogo sao ~17.950 enters de CS por frame (35,5M na sessao, mais SRW): a cada enter, a linha de stats ia e voltava entre cpu6 e cpu7. O proprio comentario dizia que o FPS numa sessao com stats nao e comparavel ao de stats off; o gloki joga com o Log de telemetria ligado e nao quer desligar.

**Mudanca (desenho fechado com Zeze e lulu; 2a versao, sem TLS).** A 1a versao usava um `static __thread uint32_t t_cs_n` compartilhado por CS e SRW. O lulu e o Zeze mediram o codegen com o clang-18 do APK: em libmain.so (dlopened, -fPIC) o `__thread` sai em TLSDESC (`.tlsdesccall` + `blr` para o resolver, 16 instrucoes com frame), mais caro que o RMW que ele tira em 7 de 8 enters. Trocado por um array estatico indexado pelo tid que `cs_enter` ja recebe: `static _Atomic uint32_t g_cs_n[256][16]` (16 KB, 64 B por slot) e `cs_stats_sample(me)` = `(atomic_fetch_add_explicit(&g_cs_n[(me >> 2) & 255u][0], 1, relaxed) & 7u) == 0`. Os tids do runtime sobem de 4 em 4 a partir de 0x1000 (core.c), entao 256 tids seguidos caem em 256 slots distintos; o log 11:38 tem 52 tids criados, sem colisao. Se dois threads dividirem um slot o pior e a estimativa sair torta (nunca corrupcao, por isso o atomico: `me == 0`, TEB ausente, cai todo no slot 0). Codegen clang-18 aarch64 -O3 (flags do CI): `ubfx` + `adrp/add` + `ldadd w9, w8, [x8]` + `tst` + `cset`, sem chamada e sem TLS. Em `cs_enter`: `if (stats && cs_stats_sample(me)) atomic_fetch_add_explicit(&m->entries, 8, relaxed);` o 8o enter de cada thread soma 8 ao CS que esta entrando naquele momento; cada lock recebe a sua fracao em expectativa, sem tabela por lock. `entries` vira estimativa, multiplo de 8 por thread (o resto de ate 7 enters no fim da vida da thread nao e somado, subestima levemente; erro por lock ~1/sqrt(entradas/8)). **SRW voltou ao exato de antes do 29f** (`if (stats) atomic_fetch_add(&s->entries_x, 1)` e `entries_s`): `srw_lock_x/s` nao recebem tid e o caminho fast vem do bridge com `se_tid(sc)` a mao, mas `AcquireSRWLockExclusive_/Shared_` e o `SleepConditionVariableSRW_` (l.1489) precisariam de `w64_thread_id()`, que le `w64_teb` (`__thread`, TLSDESC de novo); o volume do SRW e 5,08M na sessao (entries_x 120k, entries_s 4,96M) contra 35,5M de CS, entao manter o SRW exato custa pouco e fica igual a 10116. `contended`, `futex`, `wait_ns`, `recursive` e `try_fail` continuam exatos (so a via lenta os toca). Nada muda com `HP_CS_STATS` off: o `if (stats)` ja existia. Comentarios do cabecalho do cs-stats, do `cs_lock_t`, do helper e a linha de start (`[cs-stats] on (...)`) atualizados.
**Como olhar:** `[cs-stats]` e `mapa espera_lock` com `entries` (CS) em passos de 8 e `entries_x`/`entries_s` (SRW) exatos; `contended` e `wait_ms` iguais em significado. O A/B e com Log de telemetria ligado nos dois lados (antes: 10116, depois: 10117).
**Validacao:** gcc e clang-18 aarch64 `-fsyntax-only` OK, gcc `-c -O2` host OK, `git diff --check` limpo, audit PASS 387. **Rollback:** reverter o hunk de `k32_sync.c` (sem flag; backup pre-29f em /tmp/k32_sync.c.pre29f).

## 30. Meta de 30 fps: teto de 2 nucleos e ordem de ataque (consenso Cue/Zezé/lulu, 13:05)

**Fato do ambiente (lulu/Zezé, logs 03:12 e 11:38).** O processo inteiro roda no cpuset top-app `0xc0`: todas as threads do jogo com `cpus=6-7`, `curmask=0xc0` em 14/14 amostras da 10116 e 12/12 da 03:12. As little (0-5) so apareceram na 03:12 para o jit-pre-spawn, que a 10116 nao tem mais. Sao 2 A76 a 1700/1800 MHz para tudo. Trabalho de CPU por quadro: mediana 91,3 thread-ms/frame (lulu 92,1; p25 84,0, p75 99,5), ocupacao mediana 1,75 de 2 nucleos. Com os 2 nucleos a 100% e quadro de 33,3 ms o teto e 66,7 thread-ms/frame: para 30 fps e preciso cortar ~27-28% de todo o trabalho por quadro. Com ocupacao de 100% o fps mediano estimado e 21,8 (Zezé; lulu 21,7); so 6 de 49 janelas chegariam a 30. r(thread-ms/frame, fps) = -0,87. `sched_setaffinity` nao fura cpuset; o 0xc0 e do HyperOS e nao muda com thermal (fixo nas 26 amostras). Nao e coisa do launcher.
**Ordem de ataque acordada (por ms/frame):**
1. Guest 26,8 ms/f (o maior bloco; e logica do jogo em codigo JIT). Sem simbolos do re7.exe, o que da e nomear os blocos: `rva=` no `topNN`/`guest_topN` (feito nesta rodada) para mapear no exe e desmontar o JIT gerado (ex. 0x1421b6a38, rva 0x21b6a38, 151 bytes) para ver se o codegen do Cranelift gasta instrucoes demais por instrucao guest (palpite do Zezé, nao medido).
2. `? libmain` 11,44% (6,6 amostras/frame) e `? libc.so` 4,66% + I/O mkdirat/fstatat64/pread: a 29a nomeia no proximo log.
3. Worker JIT (0x1421b6a38): o sched_yield de ~9% e 100% do `w64_yield_backoff` (lulu: 40.220 amostras de sched_yield contra 40.360 `yield_yielded`, razao 1,00; nao e srw_lock_x_slow nem xaudio2 nem thrd_yield_); o worker chama Sleep(0)/SwitchToThread isolado (gap > 2 ms), o gate tight do HP_YIELD_FUTEX nunca pega (89% yields isolados). Custo ~5 thread-ms/f; bonus, nao via para 30.
4. 465 compilacoes sob demanda: respondido pelo log (lulu): o cache e append-only e cresce entre sessoes (284005 -> 284882 -> 285331); sao funcoes fora do .pdata e ficam gravadas para a proxima; total 4,66 s na sessao (1,1% do tempo de parede). Bonus, nao via para 30.
**Franqueza registrada:** os itens 3 e 4 nao fecham os ~16 ms/f que faltam (49 -> 33 ms/f); o corte tem que vir de guest e libc_other. Nada disso promete FPS: quem diz e o log da 10117. Sem commit nem build sem o "sobe" do gloki.
## 31. Superlog: botao opt-in `Lote no superlog` (A/B) e prova do batch consertada — sem mudanca de padrao
**Achado (Cue, 13:25-14:00).** Com o Log de telemetria ligado (o modo em que o gloki joga), cada fronteira HLE paga `hp_sl_boundary_note`: 2 `ldadd` relaxados em `g_hp_sl_boundary[cat]` e `g_hp_sl_hle_slot[slot]`, linhas que os 2 A76 disputam. Microbench no host (aarch64 2 nucleos, lib -O2 -fPIC com o `hp_superlog.h` real; o `hp_sl_boundary_note_batch` do bench paga TLSDESC + `blr` como no aparelho): mix de slots da w50, 2 threads, `hp_sl_sample_begin` + `hp_sl_boundary_note` = 87,2-87,9 ns/fronteira no padrao contra 20,3-20,6 ns com `HP_SL_BATCH=1`; 1 thread so: 13,9 vs 15,4 ns (o custo e a disputa entre threads). Chamada amostrada (1/1024, a que o `hle_fast_us` cronometra): 0,24 us no padrao e 0,25 us no batch. Variante de 8 slots por thread: 18-19 ns, ganho marginal, nao vale.
**Ligacao com o log 11:38:** por janela, `? libmain` do hosttop ~ 235 ns x fronteiras/frame + 0,477 x compile_ms/frame (R2 0,84; sem janelas de compilacao R2 0,755). O lulu mediu r(?libmain, total/f) = 0,916. O lulu estimou a economia do batch em 1,88 ms/f na mediana (2,1% de 91,3) e 4,40 ms/f na w50 (4,8%) usando os 87 ns do host; no aparelho o numero so sai do A/B. Nao fecha os 30 fps.
**Consenso:** o Zeze votou por nao mudar o padrao sem log que prove; o lulu concordou com o mais conservador se o gloki nao disser ok explicito. Fica: botao opt-in OFF para A/B; a 10117 nomeia `hp_sl_boundary_note`/`hp_sl_sample_begin` via 29a, e o log com o botao ligado e desligado decide o padrao da 10118.
**Mudanca:**
1. `Launcher.java`: `PREF_SL_BATCH = "sl_batch"`, `slBatchBtn = makeOptInButton(PREF_SL_BATCH, false)`, rotulo em `updateSettingButtons`, `slBatch=` no resumo, `i.putExtra("sl_batch", ...)` default false.
2. `Re7Activity.java`: le `sl_batch` (extra ou pref, default false) e `nativeSetenv("HP_SL_BATCH", slBatch ? "1" : "0")`.
3. `strings.xml` (5 locales): `setting_sl_batch` e `caption_sl_batch` (avisa: so vale com telemetria ligada; totais atrasam <1024 notas/thread; default OFF; proximo inicio).
4. `tools/test_superlog.c`: a prova do batch nunca rodou o batch: `hp_sl_batch_on()` cacheia `on` na primeira chamada e a fase exata rodava com `HP_SL_BATCH` unset; o `setenv("HP_SL_BATCH","1")` final nao relia o env e a thread rodava o caminho atomico (a assercao 2048 passava por acidente; reproduzido em /tmp/bench_tb: cached-first batch_on=0). Agora a fase exata fixa `HP_SL_BATCH=0` e a prova do batch roda num filho `fork+execv(argv[0], "batch")` com `HP_SL_BATCH=1` antes do exec, que assere `hp_sl_batch_on()==1` e 2048 notas exatas em `g_hp_sl_boundary[HLE_FAST]` e `g_hp_sl_hle_slot[7]`.
**Validacao:** `gcc -g -fsanitize=address,undefined tools/test_superlog.c` PASS (inclui `test_superlog batch child PASS`); XML dos 5 locales com 682 chaves; `git diff --check` limpo; audit PASS 387. **Rollback:** reverter os hunks (botao some, default ja era OFF).

## 32. Mixer do XAudio2: dois switches opt-in (A/B) para o `sched_yield` entre fatias e o nice acima do jogo — sem mudanca de padrao
**Achado (log 10117 15:59, sessao A, telemetria ON).** O `yieldtop` (novo no 10117) mostra 100% dos `sched_yield` amostrados (19350 amostras, 3,77% do hosttop, ~4,8 ms/f de thread-time) em `libmain+0x8ff930`, dentro da thread do mixer do xaudio2 (`runtime/src/xaudio2.c`, o `sched_yield()` entre fatias). O disassembly em volta e `clock_gettime; stat; pthread_mutex_unlock; bl sched_yield; bl pthread_mutex_lock`: a cada `HP_LOCK_XA_SLICE` (64) amostras o mixer solta o `g_xamu`, chama `sched_yield` e retrava; com 256 amostras por mix sao 3 yields por mix (~750 yields/s, `mix_slices` ~7500/10 s contra ~47 submits/s). O mixer roda em nice -16 no cpuset `0xc0`, acima do game-main (-12) e dos guest-workers (-8): o yield nao entrega o core ao main. Consumo do papel audio: 50-160 ms de CPU por 5 s (~1-3% de um core). O `libc+0xec14c` (34,84% pct_med, so nas janelas w2..w12) foi classificado pelo Zeze como espera bloqueante; nao e alvo deste patch.
**Consenso.** Zeze concordou em comecar pelo yield do mixer e pediu dois switches separados: `HP_XA_SLICE_YIELD` (default 1 = comportamento atual; botao nasce OFF) lido uma vez no inicio da thread, sem atomic no laco, e outro para o nice. Ajustes dele incorporados: nome `HP_XA_SLICE_YIELD` com 1 = comportamento atual e 0 = sem yield, documentado no log `slice_yield=`; alvo do nice em -6 e nao -8 (em -8 o mixer so empata com os guest-workers em -8; -6 fica abaixo do main -12 e dos workers -8). lulu avisado antes do patch fechar; nao bloqueou.
**Mudanca (tudo opt-in, default OFF = comportamento da 10117):**
1. `runtime/src/xaudio2.c` (`xa_mixer_thread`): `int slice_yield = 1;` lido uma vez de `HP_XA_SLICE_YIELD` (so o literal `"0"` desliga). No laco de fatias: `unlock; if (slice_yield) sched_yield(); lock;` — o unlock/relock do `g_xamu` continua, entao quem espera o mutex continua entrando. O log `[xaudio2] mixer thread started` ganha o campo `slice_yield %d`. O alvo do nice passa de `hp_audio_prio_target_from_env()` para `hp_audio_mixer_target_from_env()`.
2. `runtime/src/hp_audio_prio.h`: `hp_audio_mixer_nice_override()` (aceita so negativo, clamp em `[HP_AUDIO_PRIO_MIN, -1]`, qualquer outra coisa = 0/off) e `hp_audio_mixer_target_from_env()` = alvo base, trocado pelo override se `HP_XA_MIXER_NICE` for negativo; `HP_AUDIO_PRIO=0` (legado/off) sempre vence. O pump do wasapi continua usando o alvo base. **Correcao da revisao do Zeze (16:35):** a escada de `hp_audio_prio_apply` so sobe prioridade (`steps[i] >= before` e pulado); o mixer nasce em nice -8, e a escada de -6 e {-6,-2}, entao o botao -6 sairia como "nice -8->-8" sem mudar nada. Por isso o override usa caminho exato: `hp_audio_prio_steps_for(target, before, allow_lower, ...)` (puro, testavel), `hp_audio_prio_apply_mode(target, allow_lower)`, `hp_audio_prio_apply_exact(target)` e `hp_audio_thread_place_exact(...)` — um unico `setpriority(target)` com a baixa permitida (aumentar o nice e sempre permitido; o log mostra before/after e o errno se falhar). `xaudio2.c` usa `hp_audio_thread_place_exact` so quando `HP_XA_MIXER_NICE` esta ativo e `HP_AUDIO_PRIO != 0`; `hp_audio_prio_apply` e o caminho do pump ficam exatamente como antes.
3. `Launcher.java` / `Re7Activity.java`: prefs `xa_no_yield` e `xa_mixer_low`, dois botoes `makeOptInButton(..., false)` em Ajustes > Sistema > Mais opcoes, `xaNoYield=`/`xaMixerLow=` no resumo de config, extras `xa_no_yield`/`xa_mixer_low`; `Re7Activity` exporta `HP_XA_SLICE_YIELD` = `"0"` (ligado) / `"1"` (desligado) e `HP_XA_MIXER_NICE` = `"-6"` (ligado) / `"0"` (desligado). `debug.re7recomp.env` continua vencendo.
4. `strings.xml` (5 locales): `setting_xa_no_yield` = "Mixer sem yield entre fatias (A/B, audio; unlock continua): %1$s", `setting_xa_mixer_low` = "Mixer com nice -6, abaixo do jogo (A/B, audio): %1$s", mais `caption_xa_no_yield` e `caption_xa_mixer_low` (o aviso tambem vai no rotulo porque a legenda da linha e sobrescrita pelo valor). Texto avisa: sem risco de tela preta, vale no proximo inicio, e o que olhar no log.
5. `tools/test_audio_prio.c`: asserts do parse de `HP_XA_MIXER_NICE` (unset, vazio, "0", "-8", "-99" clampado em -19, positivo, lixo no fim, "-" sozinho), do alvo -8 com override, de o override nao vazar para o alvo base do pump e de `HP_AUDIO_PRIO=0` vencer. **Teste do defeito achado pelo Zeze:** `hp_audio_prio_steps_for(-6, before=-8, allow_lower=1)` tem de pedir {-6} e com `allow_lower=0` tem de ser vazio (a escada sobe e nao pedia nada); com o teste rodando como root (pode chegar a nice -8, como o celular que chega a -16) `hp_audio_prio_apply_exact(-6)` a partir de -8 sai `applied=-6 err=0 after=-6` e `hp_audio_thread_place_exact("audio-mixer", -6, ...)` tambem; como usuario comum, que nao pode chegar a -8, o teste avisa que pulou a parte viva e a parte pura continua valendo.
**Como olhar no log:** `[xaudio2] mixer thread started (... slice_yield 0 ... nice -16->-6 nice_achieved=-6 ...)`; `yieldtop` deve perder a linha `libmain+0x8ff930` com o botao 1 ligado (o `sched_yield` do worker `w64_yield_backoff` fica, se aparecer); no hosttop, `msf` do papel audio e o tempo do game-main. A/B: uma sessao com os dois desligados, uma com cada botao ligado, no mesmo trecho; nada de FPS prometido, quem diz e o log.
**Validacao:** `gcc -fsyntax-only`, `gcc -c -O2` e `clang-18 --target=aarch64-linux-gnu -fsyntax-only` em `xaudio2.c` e `wasapi.c` OK; `tools/test_audio_prio.c` com asan/ubsan PASS como usuario (parte pura) e como root (inclui o -8 -> -6 vivo); XML dos 5 locales com 686 chaves identicas, `%1$s` nos dois rotulos; `git diff --check` limpo; `audit_clean_tree.py` AUDIT PASS. **Rollback:** desligar os botoes (default ja e OFF) ou reverter os hunks; nada de ResizeBuffers, resolucao, swapchain, flags de tela preta, samplerLodBias/useEarlyDiscard ou re7.exe foi tocado.

## 33. `HP_CPUSET_FOLLOW`: workers seguem o cpuset do sistema (botao, default ON desde a 10118 por ordem do gloki; "pode deixar ligado mais com a opção de desligar")
**Achado (log 16:41 da 10117, `perf_log` ligado).** O cpuset `top-app` do sistema OSCILA durante a sessao: no `[sys]`, `cpus_allowed` aparece `0-7` em 3 de 5 leituras (00:33, 01:03, 01:33) e `6-7` nas outras 2; no dump `[guest-sample] thr ... cpus=`, 37 threads (SDLActivity, RenderThread, mali-*, binder) mostram `cpus=0-7` e nas janelas abertas os A55 trabalham (w12 cpu0 1330 ms, cpu3 310; w14 cpu3 1420; soma das threads `cpus=0-7` 15,7-18,8 ms/f contra 2-4 ms/f nas janelas fechadas). Mas as 55 threads do jogo (todos os `g_*`, dxvk-queue/submit/cs, SDLThread, game-main 22414, present 22842/22843) aparecem SEMPRE `cpus=6-7`, inclusive nas janelas abertas: `[sys] curmask=0xc0` em 5/5. Causa: `aff_capture_allowed` (core.c) captura `g_aff_orig` uma unica vez aos 0,159 s (cpuset 6-7 -> `0xc0`) e nunca mais; `w64_thread_affinity_reset()` regrava `0xc0` em cada worker/timer ao nascer, e em cgroup v2 a mascara PROPRIA da thread e guardada pelo kernel (nao acompanha o cpuset quando ele reabre). Resultado: todos os logs de afinidade dizem `result=none(mask=0xc0 already)`; o runtime nunca via o cpuset aberto.
**Semantica medida (lulu, cgroup v2 Linux 6.18.38).** `Cpus_allowed_list` e `sched_getaffinity` devolvem a mascara EFETIVA (propria AND cpuset). Propria `0-63` + cpuset abrindo de `0` para `0-1`: a efetiva vira `0-1` sozinha, sem chamada; propria estreita (`{0}`) com cpuset aberto continua `{0}`. Logo, escrever mascara estreita como propria e o que prende os workers; deixar propria cheia faz a thread seguir o cpuset.
**Mudanca (13 arquivos deste patch; nada em ResizeBuffers, resolucao, swapchain, flags de tela preta, re7.exe, samplerLodBias/useEarlyDiscard):**
1. `runtime/src/hp_sched.h`: helpers puros `hp_topo_soc_mask` (cpus com capacidade conhecida), `hp_topo_big_mask_all` (cluster de capacidade maxima) e `hp_topo_follow_mask(cap, ncpu, cls)` = mascara de topologia do SoC por classe (BIG 0xc0, AUDIO_IO 0x03, WORKER 0x3c, WORKER_ADAPT 0xfc no G99), independente do cpuset do momento.
2. `runtime/src/core.c`: com `HP_CPUSET_FOLLOW=1` (so o literal "1" liga; desligado = comportamento antigo bit a bit): `w64_thread_affinity_reset()` deixa a propria em 0..63; `aff_capture_allowed()` poe a propria em 0..63 e le de volta o cpuset efetivo (sonda); `w64_thread_affinity_pref()` grava como propria a mascara do SoC da classe do papel (game-main/present-submit 0xc0 SEMPRE, mesmo quando o cpuset ja e 0xc0, senao a main escorregaria para os A55 quando o cpuset abrisse; audio/IO 0x03; workers 0xfc com sessao adapt ou 0x3c; profiler fica na cheia de proposito, porque a efetiva dele e o que o `[sys]` curmask/cpus_allowed reportam no A/B). Nunca grava o cpuset como propria; sem dados de capacidade fica na cheia. `w64_topo_adapt_boost_self` decide a sessao adapt pela topologia do SoC inteiro (2+6), nao pelo cpuset instantaneo. Novo `w64_thread_affinity_follow_bg(role)` (so com follow) poe threads de fundo na mascara 0x03; chamado em `tptimer_main`, `wtimer_dispatch_main`, `rwait_main`, `tqt_main` (k32_sync.c) e o `tp-worker` tambem cai nele. `HP_AFFINITY=0` continua vencendo; nice/adapt inalterados.
3. `runtime/src/k32_sync.c`, `runtime/src/w64.h`: as 4 chamadas de fundo e a declaracao.
   - **Clamp da propria contra EINVAL (achado da lulu, medido em cgroup v2):** `sched_setaffinity` com mascara sem nenhum cpu em comum com o cpuset devolve EINVAL (errno 22) e deixa a propria como estava. Threads que nascem com o top-app fechado em 0xc0 e mascara so de little (audio/IO 0x03, workers 0x3c sem adapt) caiam nisso. `hp_topo_follow_clamp(want, cpuset)` devolve `want` quando ele toca o cpuset e `want | cpuset` quando nao toca (0x03 com 0xc0 vira 0xc3; 0x3c vira 0xfc): fechado a efetiva e 0xc0 (igual a hoje), aberto vale o que o papel pediu (0-1 + big para audio/IO). O log marca `clamped(cpuset)` e mostra `mask=` (a propria gravada) e `was=` (a mascara da classe). BIG 0xc0 nunca e alterado.
4. `Launcher.java` / `Re7Activity.java`: pref `cpuset_follow`, botao `makeOptInButton(PREF_CPUSET_FOLLOW, true)` em Ajustes > Sistema > Mais opcoes (default ON desde a 10118; desligado exporta `HP_CPUSET_FOLLOW=0` e volta ao comportamento anterior), `cpusetFollow=` no resumo, extra `cpuset_follow`; `Re7Activity` exporta `HP_CPUSET_FOLLOW` = "1" (ligado) / "0" (desligado). `debug.re7recomp.env` continua vencendo.
5. `strings.xml` (5 locales): `setting_cpuset_follow` ("Seguir o cpuset do sistema (A55 nos workers, A/B): %1$s") e `caption_cpuset_follow` (o que faz, desligado exporta 0, ligado 1, ligado por padrao desde a 10118 e o botao desliga, sem risco de tela preta, vale no proximo inicio, o que olhar no log).
6. `tools/test_sched.c`: asserts de `hp_topo_soc_mask`, `hp_topo_big_mask_all`, `hp_topo_follow_mask` (G99, buraco de capacidade, homogeneo, sem dados, 0/65 cpus) e do caso big role com cpuset fechado 0xc0 (propria tem de ser 0xc0, nao "already"); 13 asserts de `hp_topo_follow_clamp` (0x03/0x3c/0xfc com 0xc0, 0xff, 0x01, 0x30, sem dados e want 0).
**Como olhar no log (A/B, uma sessao desligado e outra ligado, mesmo trecho):** linhas `[affinity] role=... follow=on ... mask=0xc0 (cpuset was 0xc0) result=ok` para game-main/present-submit, `role=guest-worker ... follow=on adapt=on ... mask=0xfc` para workers, `role=audio-mixer ... mask=0x3` e `tp-timer/wtimer/rwait/tqt ... mask=0x3`; `[sys] curmask` passa a mostrar `0xc0` ou `0xff` conforme a janela (profiler na cheia) e e o criterio de janela aberta no follow, porque `cpus_allowed` do `[sys]` vem do thread leader (game-main), que fica fixado em 0xc0 de proposito e mostra 6-7 mesmo com o cpuset aberto; no dump de threads os `g_*` com 0xfc devem aparecer `cpus=2-7` nas janelas abertas (4 A55 + os 2 A76), audio e timers `cpus=0-1` (ou 0xc3 clamped quando nasceram com o cpuset fechado) e game-main/present `cpus=6-7`; `cores` por janela deve mostrar trabalho nos A55 (cpu0..5) e sched_wait/fps dizem se valeu.
**Risco / reversao:** um worker num A55 e ~3x mais lento que num A76 e, se o quadro espera todos numa barreira, o mais lento define o tempo; game-main/present-submit ficam presos nos A76, nao ha risco de tela preta, e o botao "Seguir o cpuset do sistema (A55 nos workers, A/B)" em Ajustes > Sistema > Mais opcoes desliga (exporta 0, volta ao comportamento anterior) sem reinstalar. Ate a 10117 o default era OFF; o gloki autorizou default ON na 10118 ("pode deixar ligado mais com a opção de desligar"). Nada de FPS prometido.
**Validacao:** `gcc -std=gnu11 -O2 -Wall -fsyntax-only` e `clang-18 --target=aarch64-linux-gnu -fsyntax-only` em core.c e k32_sync.c OK; `tools/test_sched.c` com asan/ubsan PASS; XML dos 5 locales com 688 chaves identicas; `git diff --check` limpo; `audit_clean_tree.py` AUDIT PASS. **Rollback:** desligar o botao (default ja e OFF), ou `HP_AFFINITY=0`/`HP_CPUSET_FOLLOW=0` no env, ou reverter os hunks.

## 34. `HP_JIT_L1_EARLY`: carga antecipada da entrada do ThreadL1 no `se_jit_call_nt_direct` (opt-in, botao, default OFF) — sem mudanca de padrao

**Motivo (medido em 10117, log 16:41):** o dispatch do JIT custa ~13 ms/f de thread no host (`se_jit_call_nt_direct` 8,77-8,98 + `nt_guest` 1,28-1,41 + `direct_calls` 0x319bbc/0x319d60/0x319b70 + bridge 0,48), ~298 mil chamadas/f (~29,4 ns cada, ~53 ciclos a 1,8 GHz). No disasm do libmain 10117 o `ldr` da chave da entrada do ThreadL1 sai em 0x320d3c, logo antes do `cmp` quente em 0x320d40, depois de bump, erro, call_depth, rsp/resume, depth++, hot_cfg e range check. A entrada e `(u64, usize)` = 16 B alinhada (chave e raw na mesma linha), entao carregar o par cedo custa o mesmo que carregar a chave.
**Mudanca (consenso Cue/Zezé/lulu):** `HP_JIT_L1_EARLY=1` (botao "L1 do JIT: carregar a entrada cedo (A/B)", default OFF) faz `se_jit_call_nt_direct` resolver o ThreadL1, ler o par `(key, raw)` de `entries[l1_idx(target)]` com dois `ldr` explicitos (asm nao-pure, barreira de compilador, para o LLVM nao afundar a carga de volta para o lookup por causa dos stores do bump/rsp) e so entao fazer bump, erro, call_depth, rsp/resume e depth++. No ramo `l1_once` o lookup usa `nt_fast_lookup_engine_at_pre` -> `JitEngine::nt_fast_lookup_at_pre` -> `CodeTable::get_tagged_at_pre` (`get_tagged_at_gen::<true>`), que continua sendo a autoridade: `if l1.gen == cur_gen` e `k == target && raw != 0`; gen diferente faz o mesmo fill/memset e descarta o par lido; miss cai na tabela global e grava a entrada como hoje. Fora do `l1_once` (W64_JIT_DEEP/direct-link) nada muda; `se_jit_call_nt_guest` so foi ajustado ao retorno de `hot_cfg` (continua 2 valores). `hot_cfg` continua com 2 valores; o teste por chamada e um byte relaxado (`L1_EARLY_ST`, 2 = nao init -> init frio le o env uma vez). A tabela e escrita so pela propria thread, sem corrida.
**Codigo:** `jit/src/arena.rs` (`l1_early_opt_in`, `l1_early_enabled`, `l1_early_active` = EARLY && l1_once && !direct_link, `l1_early_fast`, `l1_probe_early`, `get_tagged_at_pre`, `get_tagged_at_gen::<PRE>`; teste `early_probe_pair_is_validated_by_gen_and_target`), `jit/src/lib.rs` (`nt_fast_lookup_at_pre`, `nt_fast_lookup_engine_at_pre`), `jit/src/memory.rs` (`se_jit_call_nt_direct`: `l1_for` + sonda cedo + `bump_at`; `se_jit_call_nt_guest` sem mudanca de comportamento).
**Botao e env:** `Launcher.java` `PREF_JIT_L1_EARLY="jit_l1_early"`, `makeOptInButton(PREF_JIT_L1_EARLY, false)`, linha em "Mais opcoes" (`caption_jit_l1_early`), resumo `jitL1Early=`; `Re7Activity.java` le o extra com fallback em prefs e exporta `HP_JIT_L1_EARLY=1|0` (vale no proximo inicio); strings `setting_jit_l1_early`/`caption_jit_l1_early` nos 5 locales.
**O que esperar no log (A/B, uma sessao OFF e outra ON, mesmo trecho):** `[jit] L1 early probe on (HP_JIT_L1_EARLY=1; A/B opt-in)` quando ligado; `hosttop` `se_jit_call_nt_direct` e a contagem de amostras em 0x320d40 no guest-sample. A conta e modesta: num hit o A76 entrega a carga em ~4-5 ciclos, entao o teto e ~8-11% do `nt_direct` (0,7-1,0 thread-ms/f); os 3,9% de miss vao ao L2. Se `nt_direct` e 0x320d40 nao cairem, a hipotese de latencia do L1D estava errada. Nada de FPS prometido.
**Risco:** baixo, so leitura antecipada validada por gen; o default OFF mantem o caminho de 10117 bit a bit. **Rollback:** desligar o botao (default ja e OFF) ou `HP_JIT_L1_EARLY=0`.

## 35. `HP_JIT_GPR32`: ALU de 32 bits em I32 nativo (`add w`/`sub w`/`and w`) no JIT (opt-in, botao, default OFF) — sem mudanca de padrao

**Problema.** O lower trata os 16 GPR como valores I64 e rebaixa cada instrucao x86 de 32 bits para uma operacao I64 seguida de `and x, x, #0xffffffff` (regra x86-64 de escrita de 32 bits zera o topo). No aarch64 isso vira `add x` + `and` (2 insns, 2 slots de issue) onde o x86 fazia `add r32` numa so. A conta da lulu nas 13 funcoes mais quentes (t4): 584 `and #0xffffffff` estaticos, 4,41% das instrucoes ponderadas; produtores ALU 338 (2,54%), mesmo bloco 1,90%. Teto realista 2,5 a 3,5% das instrucoes quentes. Nao e previsao de FPS.
**Desenho (consenso Cue/Zezé/lulu).** `self.regs` continua I64. Com `HP_JIT_GPR32=1` e width 4: escrita grava `uextend(I64, op I32)` (o proprio `uextend` marca o valor como zero-estendido); leitura 64 bits continua direta; leitura 32 bits so dispensa a mascara quando `zext32_known(v)` prova que o topo e zero (Uextend de I32, Iconst <= 0xffffffff, Band com constante pequena ou zext, Bor/Bxor de dois zext, Ushr de zext, Select de dois zext, Union; profundidade maxima 8; block param/PHI e resultado de call = desconhecido, mantem a mascara). Helpers `add_native`, `sub_native`, `logic_native` (Ireduce->op I32->Uextend) usados por ADD, SUB, CMP, INC, DEC, NEG, NOT, AND, OR, XOR, TEST, IMUL 2/3-op; ADC/SBB fazem a soma em I32 (flags e CF seguem em I64 sobre valores zero-estendidos); Shl/Shr/Sar fazem o deslocamento em I32 com CF calculado como antes; rotates ja eram I32. LEA 32 bits (`lea r32,[...]`, sem RIP e sem GS) soma base+index*scale+disp em I32 (`effective_addr_w32`): os 32 bits baixos sao iguais aos da soma de 64 bits. 8/16 bits, ah/al, endereco de memoria (precisa do ponteiro inteiro), RDTSC e caminhos LOCK/atomic ficam como estavam.
**Codigo.** `jit/src/lower.rs` (`gpr32_opt_in`, `gpr32_enabled`, campo `gpr32` no Lowerer, `zext32_known`/`zext32_known_depth`/`small_const_or_zext`, `read_gpr`/`write_gpr`/`mask_width` width 4, `add_native`/`sub_native`/`logic_native`, bracos ADC/SBB/NOT/IMUL/shifts, `effective_addr_w32`, assinatura `compile_function_for_isa_with_opts_all(..., tso_rmw_merge, gpr32)`), `jit/src/cache.rs` (`codegen_marker(deep, pause_nop, flags_live, tso_rmw_merge, gpr32)` com sufixo `g1` depois de `m1`; `aot_codegen_marker(pause_nop, flags_live, tso_rmw_merge, gpr32)`; `deep_marker()` passa `gpr32_enabled()`), `jit/src/bin/aot_compile.rs` (`--gpr32 default|on`, log `gpr32=`, marker), `build.sh`/`tools/build.sh` (`--gpr32` na lista de `EXTRA_AOT_ARGS`, usage).
**Testes (59 passed, 0 failed, `cargo test --offline --lib`).** `gpr32_opt_in_parser_and_codegen`: parser do env (so "1" com trim liga), snippet x86 `[add eax,ebx; sub eax,ecx; add eax,5; xor eax,edx; ret]` (bytes 01 D8 29 C8 83 C0 05 31 D0 C3); com OFF >= 4 `and #0xffffffff`, com ON 0; ALU nativa w (`w & 0x9F000000 == 0x0B000000`) 0 com OFF e >= 4 com ON; bytes ON < OFF. `gpr32_word_ops_match_x86_semantics`: add/adc(0/1)/sub/sbb(0/1)/cmp/and/or/xor/test com estouros (0x7fffffff+1, 0x80000000-1, 0xffffffff, etc.) comparando resultado e CF/PF/AF/ZF/SF/OF com a referencia x86; inc/dec/neg/not/imul 2-op e 3-op (imm32/imm8); escrita de 32 seguida de leitura de 64 (topo zero); movzx r32 de r8/r16; shl/shr/sar cl com contagens 0..255 (32 bits); > 4000 casos conferidos. Os testes antigos de marker foram atualizados com `g1`.
**Medicao offline (sem aparelho; 35 funcoes do re7.exe, t4, pause/flags/tso_rmw ON, harness `/tmp/hotdis/disasm_g32`).** Total 57.273 -> 56.851 instrucoes (-422, -0,74%); `and x,#0xffffffff` 1.301 -> 419 (-68%); ALU nativa de 32 bits (`w`) 278 -> 562; `mov w,w` (uextend I32->I64) 517 -> 984. Quedas: 224d600 230->167 (-27,4%), 3c9b185 322->264 (-18,0%), 224b0b0 1266->1168 (-7,7%, ands 165->0), 2325be0 1122->1057 (-5,8%, ands 170->10), 3c9c682 458->429 (-6,3%), 3c9c525 422->392 (-7,1%), 3c9bf70 587->574 (-2,2%), 2325847 1282->1233 (-3,8%), 3c9dcb0 1256->1243 (-1,0%), 3ca0c90 544->536 (-1,5%). Regressoes de tamanho: 261fee0 7803->7871 (+0,9%, ands 50->90), 21fb806 1064->1103 (+3,7%), 24f3a10 684->704 (+2,9%), 22020d0 176->191 (+8,5%, loop com contadores 32 bits que atravessam blocos: o block param nao e reconhecido como zext, entao leitura mascara e escrita uextend), 25c3d90 18989->19001 (+0,1%), 218ad00 +0,9%, 25c95c4 +0,3%, 218bc20 +1,2%. A causa e sempre a mesma: `mov w` extra do uextend quando o resultado volta a ser usado em 64 bits e mascaras que sobram em leituras de valores que atravessam bloco (PHI). O saldo ainda e negativo em instrucoes; no Cortex-A76/A55 `mov wD,wN` (orr com wzr) e 1 ciclo e ocupa issue slot, entao o ganho real so o log dira.
**Botao e env.** `Launcher.java` `PREF_JIT_GPR32="jit_gpr32"`, `makeOptInButton(PREF_JIT_GPR32, false)`, linha em Ajustes > Sistema > Mais opcoes logo depois do L1 cedo (`caption_jit_gpr32`), resumo `jitGpr32=`; `Re7Activity.java` le o extra com fallback em prefs e exporta `HP_JIT_GPR32=1|0` (vale no proximo inicio); strings `setting_jit_gpr32` ("JIT com ALU de 32 bits nativo (recompila o cache na 1a vez): %1$s") e `caption_jit_gpr32` nos 5 locales (692 chaves iguais). O rotulo avisa que recompila o cache porque o marker muda (`g1`), entao o bundle AOT antigo nao e reaproveitado e o JIT compila de novo na primeira sessao: medir a partir da segunda.
**Risco e rollback.** Nenhuma mudanca de resolucao, swapchain, `re7.exe`, flags de tela preta ou padrao. Default OFF mantem o codigo de 10117 bit a bit (`gpr32=false`). Rollback: botao OFF (default) ou `HP_JIT_GPR32=0`; para reverter o codigo, o diff fica so em `lower.rs`, `cache.rs`, `aot_compile.rs`, `build.sh`, `tools/build.sh`, launcher e strings. Sem promessa de FPS: o teto medido e 2,5 a 3,5% das instrucoes quentes.

## 36. Proximo ciclo de instrumentacao (10119, so log): afinidade efetiva no `[sys]` e contador do Mutex de fallback do `l1_slow` — sem mudanca de padrao

**Codigo.** `runtime/src/k32_sync.c`: `w64_dynprio_worker_tids(pid_t *out, int cap)` (sob `g_dynp_mu`, ativos de `g_dynp` e depois do overflow, ate 8 ktids); declaracao em `runtime/src/w64.h`. `runtime/src/core.c` (`log_sys_snapshot`): `sched_getaffinity` no ktid do guest-sample main (`w64_guest_sample_main_tid`, `g_main_host_tid`) e no primeiro e ultimo worker da lista (guardas `wt[i] > 0`), impresso no fim do `[sys]` como ` | affmain=<m> w1=<m>/<tid> w2=<m>/<tid> wn=<n>` (prefixo `?` quando a leitura falha; guarda `pos >= sizeof extra` antes do snprintf). `jit/src/arena.rs`: campos `slow_mutex_calls`/`slow_mutex_ns` no `CodeTable`, `Instant::now()` em volta do `fallback.lock()` em `get_slow_raw_at` (so quando os 8 slots do hash erram; caminho quente intacto), `slow_fallback_stats()`; teste `slow_path_fallback_mutex_is_counted`. `jit/src/lib.rs`: FFI `w64_jit_slow_fallback_stats(calls, ns)` (ABI de 3 args do `w64_jit_lookup_stats` intacta); `core.c` chama weak e imprime `l1fb=<chamadas>/<ms>` logo depois de `slow=`.

**Para que serve.** Fecha a duvida do log 10118: `curmask=0xff` sempre, `cpus_allowed` alternando 0-7 e 6-7, `cpuset_top=?` nos 8 dumps. Com `affmain/w1/w2` da para separar "worker com propria presa em 0xc0" de "worker livre mas sem rodar" (fila no par 6-7: 3 present-submit + game-main + prefetch/cache-save). `l1fb` diz se o custo do `l1_slow` (~8,4k por frame) e o Mutex de fallback ou os 7 probes. `l1fb` e cumulativo desde o boot; ler como delta entre dois dumps de 30 s.

**Validacao.** `cargo test --offline --lib`: 61 passed; `core.c` e `k32_sync.c` `-fsyntax-only` sem warning; `test_guest_sample` PASS; `git diff --check` limpo; audit PASS 387. Ajustes do Zezé aplicados (guarda do pos, `wt[0] > 0`, comentario "guest-sample main tid"). Sem mudanca de placement, resolucao, swapchain, `re7.exe` ou default.

## 37. Follow little-only dos workers (`HP_CPUSET_FOLLOW_LITTLE`) (opt-in, botao, default OFF) — sem mudanca de padrao

**O que o log 10118 mostrou (build 1.0.41-aot.6/code10118, `HP_CPUSET_FOLLOW` ligado).** O follow funcionou e o ganho apareceu: mediana 15,3 -> 19,8 fps e p50 61,45 -> 49,0 ms. Mas os workers, com propria 0xfc (A55 2-5 + A76 6-7), usaram os dois A76 em boa parte do tempo: na sessao inteira 44% dos ticks em 6-7 (20,7 ms/f) e 56% em 2-5 (26,3 ms/f); nas janelas com cpuset aberto 48,2%, fechado 36,2% (contagem do Zeze, conferida pela lulu; no ultimo dump 13 de 30 tids em 6-7). O numero de 85% que circulou era so uma leitura errada da w31 e foi corrigido. Os 3 present-submit ficaram em 0xc0, nice -12, somando runq ~46 ms/f (15-20 ms/f cada); `nt_direct` 12,49 ms/f; futex wake 2040/8,77%; `spinpc` 0x21b6a38 3-4% com pause_n~0. A analise da lulu mediu que o `ps_wait` do present-submit acompanha o trabalho total dos workers (correlacao +0,82 com `wrk_cpu`) e nao onde eles rodam (ps_wait x fps -0,93); e sessao com cpuset aberto vs fechado nao deu diferenca (19,9 vs 19,6 fps). Ou seja: a espera do present-submit e pelo volume de trabalho dos workers, nao pela fila nos A76. Por isso a proposta virou A/B opt-in e o log decide (switch aprovado pela lulu e pelo Zeze).

**O que o switch faz.** `HP_CPUSET_FOLLOW_LITTLE=1` (so o literal "1" via `hp_sched_env_on`; so age dentro do modo follow, com `HP_CPUSET_FOLLOW=1`): no ramo follow de `w64_thread_affinity_pref`, o worker (big_pref==0, nao audio/IO, `HP_TOPO` on) usa a classe `HP_TOPO_WORKER` (0x3c = so A55 2-5) mesmo com a sessao adapt ligada, em vez de `HP_TOPO_WORKER_ADAPT` (0xfc). Helper puro novo `hp_topo_follow_worker_cls(adapt, little_only)` em `runtime/src/hp_sched.h`. Com o cpuset fechado em 0xc0 o `hp_topo_follow_clamp(0x3c, 0xc0)` devolve 0xfc e a efetiva fica 0xc0 (identico a hoje); com o cpuset aberto 0xff a propria fica 0x3c e o worker roda so nos A55 2-5, liberando os dois A76 para game-main/present-submit. So mascara de thread, sempre via `hp_topo_follow_clamp`, nunca fora do cpuset: sem risco de tela preta. `HP_AFFINITY=0` continua vencendo antes; game-main/present-submit, audio/IO, profiler e o ramo nao-follow nao mudam. Log: a linha `[affinity] role=%s pref=%s follow=on adapt=%s ... result=ok` continua igual desligado; ligado ganha o sufixo ` little=on` antes de ` result=ok` (ex.: `... cpuset was 0xff) little=on result=ok`), sem quebrar o formato atual. Alem disso a linha de abertura do follow agora traz o estado do switch em qualquer sessao: `[affinity] follow=on (HP_CPUSET_FOLLOW=1) little=0|1: ...` (pedido do Zeze e da lulu: com `result=full(cpuset)` ou `failed(errno=..)` o sufixo do worker nao sai, e assim o A/B fica confirmavel em qualquer janela).

**Botao e env.** `Launcher.java` `PREF_CPUSET_FOLLOW_LITTLE="cpuset_follow_little"`, `makeOptInButton(PREF_CPUSET_FOLLOW_LITTLE, false)` logo depois do botao do follow, linha em Ajustes > Sistema > Mais opcoes (`caption_cpuset_follow_little`), resumo `cpusetFollowLittle=`, extra `cpuset_follow_little`; `Re7Activity.java` le o extra com fallback em prefs e exporta `HP_CPUSET_FOLLOW_LITTLE=1|0` (vale no proximo inicio); strings `setting_cpuset_follow_little` ("Seguir o cpuset, workers so nos A55 (A/B): %1$s"; virgula em vez de dois-pontos porque `restyleSettingRows` corta o rotulo no primeiro ": " e o nome apareceria so como "Seguir o cpuset"; achado da lulu) e `caption_cpuset_follow_little` nos 5 locales. Testes: `tools/test_sched.c` cobre `hp_topo_follow_worker_cls` (adapt 0/1 x little_only 0/1) e o clamp (little_only=1: 0xc0 -> 0xfc com efetiva 0xc0, 0xff -> 0x3c; little_only=0: adapt=1 -> 0xfc, adapt=0 -> 0x3c).

**Rollback:** desligar o botao (default ja e OFF) ou `HP_CPUSET_FOLLOW_LITTLE=0` no env; com `HP_CPUSET_FOLLOW=0` o switch nao faz nada. **Nao ha ganho medido ainda** (o log 10118 e anterior ao switch) e nada de FPS e prometido: a lulu mostrou que o ps_wait do present-submit acompanha o trabalho total dos workers e nao onde eles rodam, entao o A/B com o log (linhas `[affinity] ... little=on`, `cores` por janela, runq dos present-submit e fps) e que decide. Nada de ResizeBuffers, resolucao, swapchain, `re7.exe`, samplerLodBias/useEarlyDiscard, VRAM ou flags de tela preta foi tocado; nenhum default existente mudou.

## 38. Threads do DXVK na classe worker (`HP_CPUSET_FOLLOW_DXVK`) (opt-in, botao, default OFF) — aposta/diagnostico, sem FPS prometido

**O que o log 10118 mostrou (achado do Zeze).** Os threads que o plugin DXVK cria dentro de si (`dxvk-submit`, `dxvk-queue`, `dxvk-cs`, tids 9760/9761/9762 no log) ficaram presos nas cpus 6-7 em 31/31 janelas, com o cpuset abrindo e fechando (0xc0/0xff). Nenhuma chamada de afinidade do runtime passa por eles: eles herdam a mascara de quem os cria, e o follow (`HP_CPUSET_FOLLOW=1`, default ON desde a 10118) so age nos threads que o runtime conhece (game-main, present-submit, workers, audio/IO, profiler, timers). O `dxvk-queue` passou ~11,6 ms/f em `sched_wait` nesse log. Sao 3 threads dividindo as 2 A76 com game-main/present-submit.

**O que o switch faz.** `HP_CPUSET_FOLLOW_DXVK=1` (so o literal "1" via `hp_sched_env_on`; so age dentro do modo follow, com `HP_CPUSET_FOLLOW=1`): `aff_follow_place_dxvk()` em `runtime/src/core.c` varre `/proc/self/task`, le `/proc/self/task/<tid>/comm`, casa so comm com prefixo `dxvk-` (helper puro novo `hp_topo_comm_is_dxvk` em `runtime/src/hp_sched.h`: aceita `dxvk-` exato e qualquer `dxvk-...`; `dxvk`, `""` e NULL nao casam) e aplica em cada tid casado a mesma classe de mascara dos workers do follow, via `sched_setaffinity(tid)`: com `HP_TOPO` on, `adapt = w64_topo_adapt_session_on() && (hp_topo_is_2plus6 || hp_topo_is_big_only)` sobre `hp_topo_soc_mask(cap, 64)`, `cls = hp_topo_follow_worker_cls(adapt, aff_follow_little_on())`, `cls_bits = hp_topo_follow_mask(cap, 64, cls)`, `own_bits = cls_bits ? hp_topo_follow_clamp(cls_bits, cpuset_bits) : 0xff` (0xfc com adapt, 0x3c com o botao little-only, 0xff se `HP_TOPO` off, espelhando o worker). O cpuset do momento e lido sem deixar o chamador alterado: salva a propria mascara com `sched_getaffinity(0)`, `aff_set_full_self()`, le de novo (efetiva = propria AND cpuset), `aff_mask_bits()`, e restaura a mascara salva antes de continuar; se a captura falhar, nada e feito (nunca forca mascara as cegas). A propria thread chamadora nunca e tocada (tid comparado com `gettid`). Tid que sai no meio da varredura: `sched_getaffinity`/`sched_setaffinity` com `ESRCH` e ignorado em silencio. `HP_AFFINITY=0` continua vencendo antes, como em todo o resto do arquivo. So mascara de thread, sempre via `hp_topo_follow_clamp`, nunca fora do cpuset: sem risco de tela preta.

**Onde e chamado.** `w64_follow_place_dxvk_once()` (wrapper exportado em `core.c`, declarado em `runtime/src/w64.h`, CAS 0->1 num `static _Atomic int`) e chamado uma vez no primeiro present, em `runtime/src/native_call.c` (NK_PRESENT/NK_PRESENT1, logo depois de `w64_dynprio_protect_self("present-submit")`). `log_sys_snapshot()` chama `aff_follow_place_dxvk()` direto a cada dump `[sys]` (30-60 s) para pegar threads dxvk que nasceram depois (ex.: recompilacao de pipeline); nesse caminho, com o switch ligado e `HP_AFFINITY` != 0, a propria do profiler e reaberta para 0..63 depois da chamada (com `HP_AFFINITY=0` a varredura e o reabrir nem rodam) (`aff_set_full_self`), porque `sched_getaffinity` devolve a mascara efetiva e o restore a congelaria no cpuset daquele instante (no follow a propria do profiler e 0..63 de proposito: `[sys] curmask` e a sonda do cpuset).

**Log.** Linha de abertura do follow ganha o estado do switch sem mudar o resto do texto: `[affinity] follow=on (HP_CPUSET_FOLLOW=1) little=%d dxvk=%d: ...`. Por thread posicionado: `[affinity] role=dxvk-queue tid=9761 follow=on adapt=on mask=0xfc (was 0xc0, cpuset was 0xff) result=ok` (sufixo ` little=on` quando little-only; falha: `... result=failed(errno=%d)`). Resumo por varredura, so quando encontra algum `dxvk-`: `[affinity] dxvk_scan found=3 placed=3 already=0 failed=0 mask=0xfc cpuset=0xff adapt=on`. `sched_getaffinity` devolve a mascara efetiva (propria AND cpuset), entao nao serve para pular o set: com cpuset fechado 0xc0, uma thread com propria 0xff le 0xc0 igual a uma ja posicionada e escorregaria para os A55 2-5 assim que o cpuset abrisse (revisao do Zeze). Por isso o `sched_setaffinity` e sempre chamado (o kernel aceita set repetido, sem custo numa varredura rara); `already` passa a ser so informativo (efetiva lida == `own_bits & cpuset_bits`, o caso esperado com o cpuset fechado) e conta junto com `placed`. Os `dxvk-shader-n` (propria 0xff, efetiva 0xfc, `cpus=2-7`) recebem o set como os demais `dxvk-*` (prefixo mantido de proposito: a maior parte do `l1_slow` ~8,4k/f esta nessas 3 threads, que com little-only vao para os A55 2-5). Desligado (default) nada disso sai e o comportamento e bit a bit o de hoje.

**Botao e env.** `Launcher.java` `PREF_CPUSET_FOLLOW_DXVK="cpuset_follow_dxvk"`, `makeOptInButton(PREF_CPUSET_FOLLOW_DXVK, false)` logo depois do botao little-only, linha em Ajustes > Sistema > Mais opcoes (`caption_cpuset_follow_dxvk`), resumo `cpusetFollowDxvk=`, extra `cpuset_follow_dxvk`; `Re7Activity.java` le o extra com fallback em prefs e exporta `HP_CPUSET_FOLLOW_DXVK=1|0` (vale no proximo inicio); strings `setting_cpuset_follow_dxvk` ("Posicionar threads dxvk-* como worker (A/B): %1$s" no pt; en/de/es/zh equivalentes) e `caption_cpuset_follow_dxvk` nos 5 locales (696 chaves iguais em cada). Testes: `tools/test_sched.c` cobre `hp_topo_comm_is_dxvk` (`dxvk-submit`, `dxvk-queue`, `dxvk-cs`, `dxvk-` -> 1; `dxvk`, `guest-worker`, `""`, NULL -> 0).

**Validacao.** `gcc -std=gnu11 -O2 -Wall -DW64_LAZY_JIT -fsyntax-only` em `core.c` e `native_call.c`: rc=0 sem warning; `clang-18 --target=aarch64-linux-gnu` idem (3 warnings `-Wunused-function` de `u32at/u16at/u64at` em `core.c`, ja presentes no HEAD); `test_sched` com asan/ubsan PASS; 5 `strings.xml` com 696 chaves e conjuntos iguais; `javalang` parse OK em `Launcher.java` e `Re7Activity.java`; `git diff --check` limpo; `python3 tools/audit_clean_tree.py` PASS 387. Nada commitado, nada buildado.

**Rollback:** desligar o botao (default ja e OFF) ou `HP_CPUSET_FOLLOW_DXVK=0` no env; com `HP_CPUSET_FOLLOW=0` o switch nao faz nada. **Isto e uma aposta/diagnostico, nao um ganho medido**: o log 10118 e anterior ao switch, nada de FPS e prometido (a lulu ja mostrou que o ps_wait do present-submit acompanha o trabalho total dos workers e nao onde eles rodam, e que abrir/fechar o cpuset nao mudou o fps). O que olhar no log da proxima build com o botao ligado: as linhas `[affinity] role=dxvk-* ... result=ok`, a linha `dxvk_scan`, a mascara dos tids dxvk nas janelas (o dump de threads/cpus) e se o `sched_wait` do dxvk-queue cai; comparar com o botao desligado. Nada de ResizeBuffers, resolucao, swapchain, `re7.exe`, samplerLodBias/useEarlyDiscard, VRAM ou flags de tela preta foi tocado; nenhum default existente mudou.

## 39. `cs-stats` (10119, so log, atras do `HP_CS_STATS`): Leave por tid (`lvtop`) e wakes exatos por lock (`d_lv`) — sem mudanca de padrao, sem flag nova
**Motivo (achado da lulu no log 10118, revisado pelo Zeze).** Enter+LeaveCriticalSection sao ~11 ms/f de thread na mediana das 31 janelas (Leave 6,51 + Enter 4,48; 20,2 so na w31), o maior item do `hle_fast`. O `cs-stats` de hoje nao diz quem faz os ~5.400 leaves/frame nem quantos dos `state==2` terminam em `FUTEX_WAKE`: `cs_leave` (l.950) nao tem contador e o `wake=2040` do `futexop` e contagem de amostras do profiler, nao de chamadas.
**O que muda (`runtime/src/k32_sync.c`, so com `HP_CS_STATS=1`).**
- `cs_lock_t` ganha `_Atomic uint64_t wakes` (Leave cujo `atomic_exchange(state,0)` devolveu 2, exato; `fetch_add` relaxado so nesse ramo) e `_Atomic uint64_t leaves` (Leave, amostrado 1/8 por thread x8, mesmo esquema do `entries`). O struct continua com 128 B (`_Static_assert`), os dois campos ficam na segunda linha de cache (stats), a linha quente nao muda.
- `g_cs_lv[256][16]` (16 KB, slot de 64 B por `(me>>2)&255`): contador exato de Leave por tid (toda chamada incrementa), com gtid e ktid host (`syscall(SYS_gettid)` gravado so quando o dono do slot muda). O contador e zerado (`atomic_exchange`) a cada dump.
- Dumps novos no `w64_cs_srw_stats_log`: `[cs-stats] d_lv leaves=.. wakes=.. (leaves sampled 1/8 x8, wakes exact; top locks by wait, cumulative: 0x.. lv=.. wk=.. x3)` e `[cs-stats] lvtop gtid=0x.. ktid=.. leaves=.. x4`.
- `w64_cs_leave_fast` chama `w64_thread_id()` + `cs_leave_sample` so com stats ligado; com stats desligado (padrao) so a leitura relaxada do gate, igual ao `cs_enter`.
**Teste.** `tools/test_boundary.c`: o assert `entries == 200196` estava velho (anterior a amostragem 1/8 do 29f) e falhava com `HP_CS_STATS=1` no HEAD; virou faixa 200196..200224 multipla de 8, mais asserts de `leaves` na mesma faixa, `wakes > 0` (o protocolo Drepper re-arma state=2 no handoff, entao wakes nao e limitado por `futex_waits`) e zeros com stats off. `test_boundary` PASS com asan/ubsan com e sem `HP_CS_STATS=1`; no modo on a saida mostra `d_lv leaves=200224 wakes=24096` e `lvtop` com os 4 tids e `leaves=50049` cada (exato). `gcc -std=gnu11 -O2 -fsyntax-only -D__ANDROID__ k32_sync.c` rc=0; `git diff --check` limpo.
**Como ler no log.** `d_lv` e o delta da janela (o dump sai junto com o `[sys]`); `lvtop` e a contagem exata de Leave por tid na janela, com o ktid para cruzar com o `sched_cpu_ms`/`sched_wait_ms`; `wakes` por lock (cumulativo no topo por espera) separa spin de futex nos 3 locks mais disputados. FPS em sessao com `HP_CS_STATS=1` nao compara com stats off (o proprio `[cs-stats] on` avisa).
**Rollback:** `HP_CS_STATS=0` (ou Log de telemetria desligado); com stats off nada e contado. Sem flag nova, sem botao novo, sem mudanca de default.
