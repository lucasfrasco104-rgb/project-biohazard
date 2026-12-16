# JIT Deep Opt — Project Biohazard (missão JIT profunda ARM64)

Branch local: `exp/jit-arm64-deep-opt` em worktree separada
`~/workspace/re7-jit-deep`, a partir de HEAD `117079b`
(`exp/auto-night-sprint-mali`). O clone `~/workspace/re7-work-049` tinha
18 entradas sujas de itens anteriores e **não foi tocado** (sem
stash/descartar; conferido no fim: mesmas 18 entradas, mesma branch).
**Sem push, sem build upload, sem workflow disparado.** Regras
inegociáveis respeitadas: nada de ResizeBuffers/resolução/swapchain,
nada de `re7.exe`, VRAM 1800 / `gplAsyncCache=False` /
`minSwapchainLatency=False` / ADPF / MP4 / `mali_crash_log.txt`
intactos (diff só em `jit/src/*.rs` + `runtime/src/core.c`, linha
`[sys]`). Preset e características existentes preservados; toda
mudança nova tem kill-switch ou é só telemetria/placement.

Alvo auditado: Lazy JIT `.pdata`, 270706 funções,
`sha16=2423a3ab777d4c7b` (o binário do dono não existe neste clone —
zero bytes do jogo no repo —, então nenhuma medição foi feita sobre
ele; tudo abaixo é código + testes offline).

## Auditoria do pipeline (o que já existia)

- **Unidade de compilação = função `.pdata` inteira**
  (`jit/src/decoder.rs`: CFG via iced-x86 limitado ao span `.pdata`,
  `MAX_INSNS=4096` com chunk-split; `jit/src/lower.rs`
  `compile_function_for_isa_with_tso`: um `Context` Cranelift por
  função, `opt_level=speed`, blocos internos = basic blocks do guest).
  Não é block-JIT: Jcc interno já vira `brif` do Cranelift.
- **CALL direto constante** → helper `CallNtDirect`
  (`lower.rs:1762`, `emit_call_ex`) via slot `Reloc::Abs8` +
  `call_indirect`; o helper (`jit/src/memory.rs`
  `se_jit_call_nt_direct`) faz lookup TLS L1 (4096 entradas,
  `jit/src/arena.rs` `CodeTable::get_tagged`) → tabela hash lock-free
  (524288 slots) → `invoke_jit` (hook de EH quando `has_eh`), com
  push de resume, `call_depth` e loop de tail-chain
  (`nt_finish_call`).
- **JMP externo (tail)** → `emit_tail` (`lower.rs:1743`): flush de
  estado, `c->rip = target`, `return SE_TAIL_PENDING`; quem chamou
  resolve o próximo alvo. Zero helper call.
- **RET** → flush, `c->rip = endereço de retorno`, `SE_OK`; o caller
  compara com resume e cai no tail-chain se divergir.
- **DFE já existia e é CFG-inteira**, não só intra-bloco:
  `compute_live_flags` (`lower.rs:518`) é liveness reversa com
  fixpoint sobre os blocos, gen/kill por bit (CF/PF/AF/ZF/SF/OF),
  barreiras conservadoras (indirect branch, LOCK/REP, PUSHFQ, LAHF,
  CPUID, FCMOV...), CALL/RET voláteis só em modo NT (ABI Win64).
  `set_add/sub/logic/zsp_flags` já gateavam por bit vivo, e já havia
  fusão `(CMP|TEST)+(Jcc|CMOVcc|SETcc)` com flags mortas após o
  consumidor. Flags são variáveis SSA separadas (não NZCV do ARM64):
  quem elimina é a liveness própria + DCE do Cranelift, não um
  passe de NZCV.
- **Cache em disco** já era versionado (magic/versão/helpers/ABI no
  nome e no header, caps/TSO/reload/sha16 no nome, migração
  full-reload→narrow, `.bad` em corrupção, manifest stale p/ sweep).
- **Arena W^X**: slabs de 4 MiB, batch publish com página selada,
  `clear_icache` manual (dc cvau/ic ivau) agrupado por batch.
  Entradas alinhadas a 16 B. Sem `MADV_HUGEPAGE`.

## 1) Direct Block Linking — limite provado + parte segura feita

**Patch ARM64 B/B.cond/BL in-place NÃO foi feito, de propósito.**
Evidência de que não é seguro sem reescrever o backend:

1. **Não existe site conhecido para patchar.** `CompiledCode`
   (`lower.rs`, struct) guarda só `bytes` + `relocs: Vec<(u32,u16)>`,
   e os relocs são exclusivamente slots `Abs8` de helper
   (`patch_relocs`); qualquer outro kind de reloc é erro de
   compilação. O formato do cache em disco idem (header + records
   va/flags/código/relocs). Não há metadado "offset X = call para o
   guest Y" nem no código nem no cache — descobrir sites exigiria
   desmontar a saída do Cranelift e adivinhar, ou mudar IR→backend.
2. **Páginas vivas são RX seladas com outras threads executando**
   (main A76 + sweep/workers A55 + ~90 threads guest). Flip RW numa
   página com código publicado = fault em quem estiver executando
   nela; o desenho atual (`emit_batch`/`emit_live`) existe
   exatamente para nunca fazer isso. Patch seguro pediria quiesce
   de todas as threads guest ou dual-mapping — reescrita de arena.
3. **Semântica não é só o salto.** CALL guest precisa push de
   resume, `call_depth`/limite, hook de EH (`has_eh`), flush/reload
   de estado `SeCpu` e tratamento de `SE_TAIL_PENDING`/erro. Um `BL`
   cru para a entrada do callee pula tudo isso; B.cond nem se
   aplica (Jcc interno já é `brif`; Jcc para fora vira tail-return
   com `select`, sem branch patchável). Alcance ±128 MiB do `B`
   também não é garantido entre slabs.
4. **Invalidaria o cache embutido do dono** (formato sem sites).

**Parte segura implementada — tabela de links (inline cache de
call-site):** cache TLS por thread, 1024 entradas, chave = resume PC
do CALL constante (único por instrução de call), validado contra o
alvo constante, valor = fn+tag EH (`jit/src/arena.rs` `LINK_SLOTS`,
`get_direct_link`/`publish_direct_link`). `se_jit_call_nt_direct`
consulta o link antes do L1/hash e publica no miss após
lookup/compile (`jit/src/lib.rs` `nt_direct_lookup_global`).
Zero atômicos no hot path, zero flip W^X, EH/call-depth/tail-chain
continuam no helper. Invalidação por geração junto do L1 no
re-init. Kill-switch `W64_JIT_DIRECT_LINK=0`. Contadores
hit/miss/publish com flush TLS em lote (mesma disciplina anti-
contenção dos contadores do dispatcher).

Expectativa honesta: ganho pequeno e **não provado** — o L1 por alvo
já é barato; o link cache evita eviction do L1 por outros alvos e a
sonda na tabela global. A telemetria nova (abaixo) é quem prova ou
refuta no aparelho; se `link=` mostrar hit rate baixo, desligar.

## 2) Dead Flag Elimination — completada onde faltava

A liveness reversa já existia (acima). Os buracos reais eram
mnemônicos que computavam/definiam flags **sem gate** mesmo com
todos os bits mortos. Agora gateados por bit vivo
(`Lowerer::flag_live`), sem tocar semântica de CF/OF/PF/AF nem
ADC/SBB/CMOV/SETcc/Jcc quando vivos:

- `ADC`/`SBB`: cálculo de carry-out (4–5 ops IR) só se CF vivo
  (carry-in continua lido sempre — é operando).
- `MUL`/`IMUL` 1-op: def CF/OF só se vivos.
- `CLC`/`STC`/`CMC`, `SAHF` (por bit), `PTEST` (ZF/CF/OF/SF/PF/AF
  independentes; nem computa AND/ANDN se mortos),
  `SHLD`/`SHRD` (CF/ZF/SF), `RCL`/`RCR` (CF), `CMPXCHG` (ZF).
- `compute_function_usage`: esses mnemônicos entraram na lista
  gated — função cujo único flag-write está morto não carrega nem
  flusha flags (cuidado com var indefinida: quem lê CF — ADC/SBB/
  RCL/RCR/CMC — continua marcando `uses_flags` via `rflags_read`,
  e def gateado com algum bit vivo implica load de entrada).

**Telemetria:** contador compile-time de flag-writes definidos
(written|cleared|set, undefined fora) vs provados mortos
(`lower.rs` `record_flag_dead_stats`), exposto no `[sys]`.
Isso mede a DFE inteira (a que já existia + esta) em % real no log
do dono, em vez de afirmar ganho.

## 3) Superblock / peephole / placement

- **Superblock fall-through:** já é o desenho (função inteira, CFG
  completo, staging empacota vizinhos `.pdata`, sweep em ordem de
  manifest). Nada a agrupar sem mudar a unidade de compilação.
- **Peephole novo:** fusão estendida de `(CMP|TEST)` para
  `SUB` (cc unsigned+signed completo, com writeback), `AND|OR|XOR`
  (cc de CF=OF=0, writeback; `xor reg,reg` vira zero direto),
  `ADD|INC|DEC` (só cc ZF/SF — CF/OF/PF/AF exigiriam a computação
  completa que a fusão evita), sempre só com flags mortas após o
  Jcc/CMOVcc/SETcc consumidor, nunca com LOCK, decisão de suporte
  antes de ler/escrever operando (None nunca deixa estado parcial).
- **`MADV_HUGEPAGE`** best-effort nos slabs de 4 MiB
  (`arena.rs:553`), logado uma vez com o rc — THP desligado/16 KiB
  pages no Android = no-op inofensivo, nunca falha a alocação.
- **Alinhamento 64 B** para entradas ≥1 KiB (16 B nas demais):
  entrada/prólogo não atravessa cache line. É só placement —
  bytes gerados e formato do cache inalterados por esta parte;
  padding ≤48 B por função grande no batch.

## 4) Cache v6 + telemetria runtime.log

Bytes gerados mudaram (DFE + fusão), ABI de helper não. Bump
`RE2JIT05/v5 → RE2JIT06/v6` (`cache.rs:33`) **sem cold-start**:

- Cache mutável v5 do dono (r1 ou r0) **migra**: cópia com header
  reescrito via tmp+sync+rename, fonte byte-idêntica intacta,
  prefixo válido só (tail truncado cai), sem merge se o alvo já
  existe, kill-switch `W64_JIT_CACHE_MIGRATE=0` continua valendo.
  Ordem de candidatos p/ alvo r1: v6-r0 → **v5-r1 (cache quente
  dele)** → v5-r0 → v4. Para alvo r0, r1 continua proibido em
  qualquer geração (JIT Compat não carrega código narrow).
- Bundle AOT v5 embutido/seeded **carrega como fallback** de
  geração anterior (mesma ABI), logado; v6 tem preferência.
- Manifest stale do sweep reconhece v6/v5/v4.
- Corrupção continua indo para `.bad`, nunca truncada em silêncio.

**Telemetria** na linha `[sys]` do `runtime.log`
(`runtime/src/core.c`, novo ABI `w64_jit_deep_stats`):

```
| jitdeep link=<hits>/<miss> pub=<publishes> tail=<hops> direct=<calls> \
  flags_dead=<mortas>/<total> (<%>) compile_avg_us=<média>
```

Hit rate do L1 já estava na mesma linha (`l1=`); compilados vs
cache-loaded em `jit=`. Tempo médio de compilação medido no choke
point `compile_one` (demand + especulativo + sweep; hit de cache
não conta como compile). Contadores hot-path (link/tail/direct)
com batch TLS de 8192 — sem `fetch_add` por transição.

## Commits locais (sem push)

1. `590e614` arena: MADV_HUGEPAGE + alinhamento 64 B (placement).
2. `1feffbe` DFE completa + telemetria de flags mortas.
3. `0a8be96` fusão SUB/ADD/AND/OR/XOR/INC/DEC + Jcc/CMOV/SETcc.
4. `296b757` direct-link site cache + telemetria `[sys]`.
5. `26ea252` cache v6 com migração v5 + fallback AOT v5.
6. (este relatório)

## Testes offline

- Baseline antes: **20/20**. Depois: **25/25** (`cargo test` em
  `jit/`, host x86-64; snippets também compilam p/ ARM64 baseline e
  LSE+FP16+DotProd via Cranelift nos testes existentes — bytes
  ARM64 não executam aqui, e não há target `aarch64` instalado
  neste ambiente para `cargo check` cruzado).
- Novos: alinhamento/placement em batch; DFE ADC/SBB/MUL/PTEST/
  CLC/SHLD mortos vs vivos (carry/borrow/ZF chegando no SETcc);
  fusão arith com writeback (SUB/AND/OR/XOR/ADD/INC/DEC + JE/JZ/
  JS/JNZ/CMOVB/SETNZ); link cache hit/miss/validação de alvo/tag
  EH/invalidação por clear; migração v5→v6 e AOT v5 via
  `open_and_load` com fonte intacta e append no arquivo v6.
- `gcc -fsyntax-only -DW64_LAZY_JIT -Iruntime/include -Iruntime/src
  runtime/src/core.c` limpo. `tools/audit_clean_tree.py` PASS.
  `git diff --check` limpo em cada commit.

## Riscos / o que NÃO está provado

- **Nenhum ganho de FPS provado.** DFE/fusão removem ops IR em
  padrões reais, mas a magnitude no Mali-G57 só o log dele diz
  (`flags_dead %`, `link=` hit rate, `compile_avg_us`). Link cache
  pode ser neutro — kill-switch pronto.
- Código gerado novo só roda de verdade no aparelho; testes host
  executam os mesmos snippets em x86-64 e compilam p/ ARM64.
- Migração copia o cache v5 uma vez (disco extra = tamanho do
  cache; fonte mantida p/ rollback). Se o disco estiver cheio, a
  cópia falha logada e o boot é frio — nada é destruído.
- THP pode simplesmente não existir no kernel dele (rc no log).

## Como testar (quando o dono mandar subir — não subir sem ordem)

1. Build normal da branch; instalar **por cima** (cache v5 no
   aparelho é o ponto do teste).
2. No `runtime.log`: `[jit] cache migrated ...re2jit-v5-... ->
   ...re2jit-v6-...` (ou `aot bundle previous generation v5
   accepted`), `cached=` próximo do de antes (não zero),
   `[jit] direct-link site cache on`,
   `[jit] code arena MADV_HUGEPAGE rc=...`.
3. Jogar a mesma cena de sempre e mandar o log: comparar
   `jitdeep link=` hit rate, `flags_dead %`, `compile_avg_us`,
   `l1=` e FPS vs build anterior. A/B rápidos sem rebuild:
   `W64_JIT_DIRECT_LINK=0` desliga o link cache;
   `W64_JIT_CACHE_MIGRATE=0` força boot frio (não recomendado).
4. Rollback: voltar a build anterior — o cache v5 continua lá
   intacto e volta a ser o arquivo usado.
