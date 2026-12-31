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
| `HP_DXVK_PRESENT_PROBE` | OFF | `=1` (exato) | só medição no DXVK 3.2.1 (`dxvk_presenter.cpp`): a cada 150 presents loga `avg/max ms` de `wait_pend`, `pre_wf`, `acq`, `acq_rec`, `qpres`, `post_wf`, `post_acq` | `=0` ou remover |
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
