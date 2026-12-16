# Compilar antes de iniciar lento — investigação e correção local

Base: `def32f2` (integra 0.5.15-exp/56). Branch local `exp/compilar-antes-lento`,
worktree `~/workspace/re7-compilar-lento`. **Nada subiu, nenhuma build foi
disparada, versão não foi bumpada** (bump só na build que o Eai mandar subir).
Sem tocar em ResizeBuffers/resolução/swapchain, sem patch em `re7.exe`,
sem invalidar/recompilar cache pronto.

## O que os logs recentes provam

Logs analisados: `re7-log-20261216-021130`, `-111409`, `-112008`, `-161618`.

- **Nenhum log recente é uma sessão "Esperar compilar"**: `jitPrecompileWait=false`
  nos três logs que têm o campo. A taxa do modo esperar é inferida do código +
  da janela full-duty medida no log das 02:11 (ver abaixo), não de uma sessão
  esperar real. Isso fica explícito: ganho do boost é **hipótese até o log do
  celular mostrar**.
- **Cache pronto não recompila** (já era assim na base, mantido): log 11:14
  `jitPrecompileAll=true` → `[jit-pre] off reason=all_complete_cache_present
  entries=270706 covered=270701 missing=5 loaded=285083` — zero workers.
  O gate de cobertura (270.706 `contains_quiet`) roda entre +1,691s e ~+1,70s:
  não é o gargalo.
- **Boot com cache pronto também não é o gargalo**: `jit_init total_ms` =
  1074 / 1227 / 1490 ms (sha ~430 ms + cache_load 630–1051 ms, 285 mil funções).
- **O gargalo é o sweep da cauda que falta**, medido no log 02:11
  (0.5.12, `jitPrecompileAll=true`, cache parcial 192.791 funções,
  faltando ~99 mil entradas no display ao fim do log):

  | janela | regime | queue/s | published/s | CPU/thread |
  |---|---|---|---|---|
  | t=0–15s | full duty (pré-present) | 311 | 235 | 96% |
  | t=15–150s | half duty (gameplay/loading) | ~200–240 | ~140–190 | 65–81% |
  | t=150–254s | half duty, gameplay pesado (3–10 presents/s) | 36–180 | 38–138 | 74–83% |
  | total 0–254s | — | 160 média | 127 média | 74% |

  A essa taxa, os ~99 mil que faltavam levariam ~5,3 min mesmo em full duty
  contínuo, e 9–36 min no half duty de gameplay. Cache frio (270.706 na fila)
  seria ~14,5 min em full duty.

## Causa provada (código)

O modo "Esperar compilar" era, por desenho, o caminho mais fraco da máquina:

1. **Só 2 workers**: Java manda `W64_JIT_PRECOMPILE=1` (ligado), o nativo
   mapeia `""|"1"` → 2 threads (`maybe_spawn_inner`).
2. **Presos nos little cores**: `pin_little_and_nice()` fixa afinidade nos
   A55 (`affinity=little([0, 1, 2, 3, 4, 5])` nos logs) — os 2 A76 do
   Helio G99 ficam ociosos enquanto o usuário espera atrás do overlay.
3. **nice +10**: prioridade baixa mesmo sem gameplay competindo.
4. Half duty assim que há presents, **exceto** com o hold do esperar
   (full duty já existia). O sleep de duty nem é o limitador principal:
   a fatia de 8 ms estoura numa função só, então o half duty efetivo mediu
   65–83% de CPU/thread. O limitador é nº de threads × classe de núcleo × nice.

Ou seja: esperar compilar usava 2 de 8 núcleos, os mais fracos, com
prioridade baixa — enquanto a tela de espera é justamente o momento em que
a máquina inteira está livre.

## Correção (só `jit/src/precompile.rs` + comentário no `Re7Activity.java`)

**Boost workers só no modo esperar explícito:**

- Quando full sweep + hold armado (`W64_JIT_PRECOMPILE_WAIT=1` +
  `precompile_wait.hold`), spawna workers extras até **6 no total**
  (teto também `cores-1`): no G99, base 2 + boost 4.
- Boost: afinidade em **todos os núcleos**, nice **+5** (overlay/menu ainda
  preemptam), full duty enquanto o hold existe (regime que já existia).
- **Entrar antes do fim**: boost só estaciona na fronteira do chunk —
  termina o chunk claimed (≤64 entradas, half duty), depois estaciona e
  não claima nada novo. Gameplay fica com o footprint base exato de antes
  (2 little, nice +10, half duty, backpressure intacto).
- Se a fila inteira já foi claimed, boost estacionado **sai** em vez de
  estacionar pra sempre; o último worker a sair escreve `tag=complete`.
- Background durante a espera: boost desclaima o chunk antes de estacionar
  (mesmo padrão do park de backpressure), pra um kill em background não
  transformar até 4 chunks extras em claimed-skip permanente.
- `wait_hold_cached` nasce `true` quando o hold está armado: sem isso os
  workers estacionariam/half-duty nos primeiros ~500 ms até o primeiro
  re-stat do arquivo.
- Kill-switch: `HP_PRECOMPILE_WAIT_BOOST=0` volta ao esperar base-only.
- **Cache pronto continua zero workers**: o boost é dimensionado depois do
  fast path `all_complete_cache_present` e só sobre a fila de missing —
  nunca recompila o que já está em cache. Formato de cache, checkpoint,
  claimed/poison, publish e demand JIT intactos.

Logs novos pra conferir no celular (quando houver cauda faltando):
`[jit-pre] wait boost base=2 boost=4 total=6 cores=8`,
`[jit-pre] boost worker N affinity=all([0, 1, 2, 3, 4, 5, 6, 7]) nice=5`,
e `base_workers=/boost_workers=` na linha `start`. A taxa comparável é
`queue_done`/s nas linhas `progress` contra os ~311/s full-duty de 2 threads.

## Ganho esperado — hipótese, não promessa

Escala perfeita de 2→6 threads não acontece: publish sob `compile_lock`
(`publish_max_ms` já bateu 89 ms no log), checkpoint serializado a cada
chunk de 64, append de cache e térmica do G99 limitam. Hipótese razoável:
**~1,8–2,5×** na cauda do esperar (ex.: ~99 mil entradas de ~5,3 min pra
~2,1–3 min). **Não provado** — só o log do celular numa sessão esperar com
cauda faltando decide. Não limpar o cache pra testar: com cache completo o
boost nem spawna, por desenho; o teste real acontece quando faltar cauda
(mudança de codegen, import parcial).

Riscos aceitos e limitados: 6 threads full-duty esquentam mais durante a
espera (usuário pode entrar antes a qualquer momento; stall de 120 s libera
o overlay sozinho); 4 contextos Cranelift extras + batches ≤128 KiB por
worker de memória transitória.

## Testes

- Baseline na base `def32f2`: `cargo test --lib precompile::` → 15/15.
- Depois da correção: `cargo test --lib precompile::` → **17/17**
  (novos: `wait_boost_only_for_explicit_wait_full_sweep`,
  `boost_parks_only_at_chunk_boundary_after_hold_release`).
- Suíte inteira da lib: `cargo test --lib` → **39/39**.
- Sem SDK Android/CI local: compilação do APK é prova do CI depois do
  "sobe" do Eai + bump de versão. `cargo fmt` indisponível no toolchain
  local (componente não instalado); estilo seguido manualmente.
