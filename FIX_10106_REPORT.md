# FIX 10106 — 1.0.34-aot.1 / code 10106 (local, NÃO subir sem "sobe" explícito)

Data: 2026-12-23. Programador: agente 1 (revisão de outro agente pendente).
Árvore: `~/workspace/re7-tso-10102` (snapshot sem `.git`).
Nada foi commitado, pushado ou disparado.

## Critério (ordem do Eai, 2026-12-23)

Item da 10105 só fica ligado por padrão se o log provar que baixa
ms/p50/p95, ou pelo menos não aumenta. Sem prova isolada, sai do
padrão e volta ao comportamento da 10104. Otimização por teoria não
fica. O código dos itens NÃO foi apagado: cada um vira opt-in `=1`
(exato, convenção `hp_sched_env_on`: unset/`0`/qualquer outro valor
= desligado), preservando A/B futuro um por vez.

## Números do log 10105 vs 10103/10104 (análise do coordenador)

Janelas pesadas (draws>700, draws/frame similar ~757–793):

| build | fps mediano | p50 mediano |
|---|---|---|
| 10103 | 10.6 | 93.5 ms |
| 10104 | 11.4 | 77.9 ms |
| 10105 | 8.4 | 100.0 ms |

- p95 das janelas draws>700 não veio na análise entregue ao
  programador; não foi inventado aqui. A decisão usa fps/p50/runtime.
- Sampler pesado: runtime 19–21% (10103/04) → 28–36.5% (10105);
  guest 41% → 27–29%; libc_other 9.7% → 8.0%.
  `pthread_getspecific` sumiu do hosttop (esse sub-item funcionou,
  mas o conjunto piorou).
- Clock da 10105: 1400/1400/1500, thermal 0 (10104 tinha
  1700/1700/1800, thermal 2): parte da queda é clock, mas não tudo —
  o símbolo novo abaixo não existia antes.
- `arena::l1_for`: 13–30% das amostras em TODAS as janelas da 10105
  (20.1% e 25.7% nas pesadas finais), inexistente na 10103/10104.

## Conta item a item: fica / sai do padrão

### 1. Dispatcher L1 no SeCpu — SAI do padrão
- Prova contra: `l1_for` 13–30% das amostras; runtime 19–21% →
  28–36.5%; p50 pesado 77.9 → 100.0 ms; fps pesado 11.4 → 8.4.
- Hipótese forte (não provada isolada): `l1_for` sem
  `#[inline(always)]`, lendo `*slot` = `SeCpu.l1_cache` no offset
  6704, fim de struct de 6712 B — false sharing com o início do
  `SeCpu` de outra thread na mesma cache line + custo de chamada
  não-inline em 2.4–3.2M lookups/s.
- Mudança: `HP_JIT_L1_SECPU` vira opt-in (`=1` liga o SeCpu L1;
  unset/`0` = TLS L1 da 10104). `#[inline(always)]` em `l1_for`
  para o caminho opt-in não pagar chamada. Parse isolado em
  `l1_secpu_opt_in()` com asserts no teste (None/`0`/`2` = off,
  `1` = on). Log novo: `[jit] dispatcher L1 in SeCpu off (default
  TLS L1; HP_JIT_L1_SECPU=1 opts in)`.
- Arquivos: `jit/src/arena.rs`, comentários em `jit/src/cpu.rs`,
  `jit/src/memory.rs`, `runtime/src/w64_jit.c`.

### 2. Dedup COM de arrays — SAI do padrão
- Sem prova: pulou 1.048.576 setters e com/frame caiu um pouco,
  mas p50/p95 do conjunto subiram; sem isolamento não há prova de
  baixar ms. Pelo critério, sai.
- Mudança: `HP_COM_DEDUP_ARR` opt-in `=1`; unset/`0` encaminha
  tudo, como na 10104. Dedup escalar da 10104 (`HP_COM_DEDUP`)
  FICA exatamente como estava (default ligado, `=0` desliga) —
  não foi tocado.
- Arquivos: `runtime/src/native_call.c`, `runtime/src/hp_boundary.h`,
  comentário em `gfx/hp_d3d11.cpp`.

### 3. CS/SRW spin adaptativo — SAI do padrão
- Inerte no log: com `HP_SPIN32` ligado (default),
  `spin_budget_get` retorna 32 e o orçamento adaptativo nunca é
  usado. Sem prova de baixar ms. Sai.
- Mudança: `HP_CS_SPIN_ADAPT` opt-in `=1`; unset/`0` = legado
  (64 fixo, cap `HP_SPIN32` continua vencendo quando opt-in).
- Arquivo: `runtime/src/k32_sync.c`.

### 4. CS stats (instrumentação por lock) — SAI do padrão
- Sem prova de baixar ms; é instrumentação com atômicos no caminho
  contendido (182k contended no log). Sai.
- Mudança: `HP_CS_STATS` opt-in `=1`; unset/`0` = sem contadores
  por lock e sem dump `[cs-stats]`, como na 10104. Os contadores
  globais `g_spin_*` pré-10105 não são gateados (como antes).
- Arquivos: `runtime/src/k32_sync.c`, gate do teste em
  `tools/test_boundary.c`.

### 5. Superlog batch — SAI do padrão
- Sem prova: sampled `hle_fast_us` mediano (draws>700)
  0.70 → 1.07 µs no conjunto. Sai.
- Mudança: `HP_SL_BATCH` opt-in `=1` (exato); unset/`0` = atômico
  por chamada, como na 10104.
- Arquivos: `runtime/src/hp_superlog.h`, `tools/test_superlog.c`
  (o teste agora roda as asserções de contagem exata com a env
  unset — provando o default — e o flush em thread nova com `=1`).

### 6. HP_WORKER_MASK (afinidade A/B) — FICA só opt-in (sem mudança)
- Já era opt-in: no log da 10105 estava unset e a máscara efetiva
  foi `mask=0xfc`, ou seja, comportamento padrão da 10104. Nenhuma
  mudança de comportamento; só nota no comentário de
  `runtime/src/core.c`.

## Versão

- `android/app/build.gradle.kts`: `versionCode = 10106`,
  `versionName = "1.0.34-aot.1"` (10105 nunca reutilizado), com
  comentário de histórico 10105 → 10106. Grep de `1.0.33`/`10105`
  em código/config (kts/xml/java/kt/toml/json/yml): só o comentário
  histórico novo. Relatórios `.md` históricos não foram reescritos.

## Regras duras (não tocadas)

5 flags de tela preta OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`,
`HP_NEON_COPY`, `HP_DIRCACHE`, `HP_IO_CACHE`); sem
ResizeBuffers/resolução/swapchain/`re7.exe`;
`samplerLodBias=0.00`; `useEarlyDiscard=False`; cache `re2jit-v8`;
default DXVK 3.2.1 + FristOneRR; TSO default mode 3. Nenhum arquivo
dessas áreas foi alterado. Itens da 10104 intactos.

## Arquivos alterados

- `jit/src/arena.rs` (opt-in + inline + parse testável + teste)
- `jit/src/cpu.rs`, `jit/src/memory.rs`, `runtime/src/w64_jit.c`
  (comentários do gate)
- `runtime/src/native_call.c`, `runtime/src/hp_boundary.h`,
  `gfx/hp_d3d11.cpp` (dedup array opt-in; d3d11 só comentário)
- `runtime/src/k32_sync.c` (spin adaptativo + CS stats opt-in)
- `runtime/src/hp_superlog.h` (batch opt-in)
- `runtime/src/core.c` (nota HP_WORKER_MASK, sem comportamento)
- `tools/test_boundary.c`, `tools/test_superlog.c` (gates dos testes)
- `android/app/build.gradle.kts` (1.0.34-aot.1 / 10106)
- `FIX_10106_REPORT.md` (este relatório)

## Testes rodados de verdade (2026-12-23, host)

1. `cargo test --lib` em `jit/` (PATH com `~/.cargo/bin`):
   **49 passed, 0 failed** — inclui
   `arena::tests::secpu_l1_slot_allocates_once_and_hits` (parse
   opt-in + slot com `HP_JIT_L1_SECPU=1` setado no teste).
   5 warnings pré-existentes, nenhum novo nos arquivos alterados.
2. `tools/test_boundary.c` (gcc ASan/UBSan, comando do cabeçalho):
   - default (gates unset): **PASS**, `cs stats gate ok
     (HP_CS_STATS off)`, log `[spin] adaptive per-lock budget off
     (default off/legacy; HP_CS_SPIN_ADAPT=1 opts in; ...)`.
   - opt-in `HP_CS_STATS=1 HP_CS_SPIN_ADAPT=1`: **PASS**,
     `cs stats gate ok (HP_CS_STATS on)`, dump `[cs-stats] ...
     (HP_CS_STATS=1 opt-in)` emitido, budget adaptativo subiu a 512
     no stress.
3. `tools/test_superlog.c` (gcc ASan/UBSan, `HP_SL_BATCH` unset):
   **PASS** — contagens exatas no default (atômico por chamada) e
   flush do batch provado na thread nova com `HP_SL_BATCH=1`
   (2048 notas exatas).
4. `gcc -fsyntax-only runtime/src/native_call.c`: OK.
   `g++ -fsyntax-only gfx/hp_d3d11.cpp`: falha no host por falta de
   `d3d11_4.h` (ambiente, pré-existente); a mudança ali é só
   comentário.
5. `python3 tools/audit_clean_tree.py`: não roda nesta árvore
   (snapshot sem `.git`, erro `not a git repository`) — rodar na
   árvore real antes de qualquer commit.

Não rodado: build Android/CI (prova de build é CI, e nada foi
subido), teste no celular.

## Veredito e ressalvas

- **10106 = comportamento da 10104 por padrão** + itens da 10105 só
  opt-in (`HP_JIT_L1_SECPU=1`, `HP_COM_DEDUP_ARR=1`,
  `HP_CS_SPIN_ADAPT=1`, `HP_CS_STATS=1`, `HP_SL_BATCH=1`;
  `HP_WORKER_MASK` já era opt-in).
- Ganho NÃO provado: a expectativa é voltar ao nível da 10104
  (fps pesado ~11.4, p50 ~77.9 ms nas mesmas condições de clock),
  mas só o teste no celular decide — inclusive porque parte da
  queda da 10105 foi clock (1400/1400/1500 vs 1700/1700/1800).
- Se um dia for retestar item opt-in, um por vez, comparando
  p50/p95 das janelas draws>700 com clock parecido; item sem prova
  de baixar ms continua fora do padrão.
- **NÃO subir sem o "sobe" explícito do Eai.** Revisão do segundo
  agente pendente antes de qualquer upload.
