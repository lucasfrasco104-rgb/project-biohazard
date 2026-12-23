# FPS 10105 — 1.0.33-aot.1/code 10105 (local, NÃO subido)

Programador (um programa, outro revisa depois). Implementado um
item por vez sobre a 10104 verde/testada. Nada subido/commitado/
dispatchado. Revisão da 10105 apontou bloqueantes no dedup de
array; corrigidos nesta mesma árvore (seção 2 reescrita):
*SetConstantBuffers1 invalida as entradas CB, SwapDevice-
ContextState e SOSetTargets invalidam o contexto inteiro,
gerações hazard direcionais gen_srv/gen_rt (CB/sampler/VB/VP/
scissor em gen 0), doc de máscara corrigida (0x3f = little x6,
0xfc = {2..7}), L1 aninhado propagado de volta, contadores CS
gateados por HP_CS_STATS, header do hp_boundary.h atualizado.
Sem promessa de FPS nem de 30 estáveis: cada item é
equivalência de semântica + menos custo por chamada/espera;
ganho real só o teste no celular diz. Kill-switch em todo item
de risco.

Contexto do log pesado (10104): guest ~41%, wait ~28%,
runtime ~20%, libc_other ~10% (`pthread_getspecific`),
fronteira ~51k/frame, CS Enter/Leave ~35–43% das chamadas,
COM ~10,6k/frame, draws ~750, dedup escalar pulou >2M.

## 1. Dispatcher JIT sem pthread_getspecific — FEITO (maior potencial)

Prova da causa: o L1 do dispatcher (`jit/src/arena.rs`,
`get_tagged`, chamado em toda transição guest→guest; comentário
no código: 2,4–3,2M lookups/s) vivia num `thread_local!` do
Rust, e os contadores tail/direct em outros dois
(`jit/src/memory.rs` `bump`). No alvo `aarch64-linux-android`
não existe o cfg `target_thread_local` (conferido com
`rustc --print cfg`), ou seja, `thread_local!` do std no
Android é baseado em pthread key: cada `.with()` paga
`pthread_getspecific` + guarda de init. Isso casa com os ~10%
de libc_other do sampler. O nosso C não era o culpado: minSdk
29 já compila `__thread` como TLS nativo IE (conferido com
clang `--target=aarch64-linux-android29`: `mrs TPIDR_EL0` +
`tprel`, sem `__emutls_get_address`), e o único
`pthread_getspecific` do runtime (scratch, hp_wave4.c) já era
cacheado em `__thread`.

Mudança: o `ThreadL1` passa a morar num ponteiro no fim do
`SeCpu` (`l1_cache`, offset 6704, struct 6704→6712; append-only,
todos os offsets existentes e o cache `re2jit-v8` intactos —
código gerado só embute offsets, conferido: nenhum
`size_of::<SeCpu>` em lower/cache/precompile). Primeira
utilização aloca uma vez e guarda no slot; caminho quente =
1 load + null-check. SeCpu é por thread guest a vida toda
(`t_secpu` em w64_jit.c; callback aninhado copia o ponteiro do
SeCpu externo — mesma thread, mesmo L1, mesma garantia do TLS).
Contadores tail/direct migraram para dentro do ThreadL1
(`tail_pending`/`direct_pending`, mesmo flush em lote de 8192
para os mesmos globais). Chamadores sem SeCpu (precompile,
stats, testes) seguem no L1 TLS antigo. `lookup_stats`/
`link_stats` continuam flushando o pendente TLS da thread do
profiler; pendentes do SeCpu flusham no lote de 8192 como
antes (lag documentado, só telemetria).
Kill-switch: `HP_JIT_L1_SECPU=0` nunca guarda o ponteiro —
tudo volta ao caminho TLS exato. Log `[jit] dispatcher L1 in
SeCpu on/off` uma vez. Correção da revisão: se o L1 for
alocado pela primeira vez dentro de um callback aninhado
(slot externo ainda null, alocação cai no SeCpu local de
pilha), o ponteiro é propagado de volta pro SeCpu heap no
retorno — sem isso ele vazava com o frame e o próximo
dispatch externo alocava um segundo L1 frio. Slot externo já
preenchido nunca é sobrescrito (aninhamento mais fundo).
Ressalva: alocação do ThreadL1 (~88 KiB/thread) é vazada como
o próprio SeCpu já era (calloc nunca liberado); churn de
threads guest tem o mesmo custo de antes +88 KiB/thread morta.
Arquivos: `jit/src/cpu.rs`, `jit/src/arena.rs`, `jit/src/lib.rs`,
`jit/src/memory.rs`, `runtime/src/w64_jit.c`.
Teste: `cargo test --release` 48 passed + teste novo
`secpu_l1_slot_allocates_once_and_hits` (aloca uma vez, ponteiro
estável, hits, contadores no mesmo L1).

## 2. COM dedup de setters de array — FEITO

10104 só deduplicava escalares; os setters de array seguiam
encaminhando (CB/SRV/samplers/RT/VB/VP/scissor, vários por
draw × ~750 draws). Agora a tupla guardada é o CONTEÚDO do
array copiado da memória guest (count com cap, zero-padded),
nunca o ponteiro do array: conteúdo mudado atrás do mesmo
ponteiro é miss; religar os mesmos ponteiros é redundante no
DXVK independente do conteúdo do recurso (dirty de Map/Update
não passa pelo bind).
Kinds novos: `NK_DEDUP_CB` (*SetConstantBuffers),
`NK_DEDUP_ARR` (*SetSamplers), `NK_DEDUP_SRV`
(*SetShaderResources), `NK_DEDUP_RT` (OMSetRenderTargets, DSV
na tupla), `NK_DEDUP_VP` (RSSetViewports ≤4, struct 24B por
conteúdo), `NK_DEDUP_SCISSOR` (≤4, 16B), `NK_DEDUP_VB`
(IASetVertexBuffers, buffers + stride|offset empacotados).
Cap count ≤8 (VP/scissor ≤4); acima do cap ou ponteiro
obrigatório NULL = encaminha e envenena o slot (count=~0
nunca hit). Array NULL em CB/SRV/sampler/RT = desliga tudo
(semântica D3D11) = tupla zerada.
Hazard (o ponto de segurança, corrigido na revisão): o DXVK
desliga internamente recurso ligado como SRV ao ligar como
RT/UAV e vice-versa. A primeira versão usava uma geração só
por contexto — SRV VS encaminhado e SRV PS encaminhado se
expulsavam mutuamente e nenhum dos dois repetido dava hit.
Agora são duas gerações direcionais por contexto: entrada
SRV carrega `gen_srv`, entrada RT carrega `gen_rt`. SRV
encaminhado sobe só `gen_rt` (pode ter desligado um RT,
nunca outro SRV — VS+PS SRV repetidos dão hit); RT
encaminhado sobe só `gen_srv`; set de UAV
(`CSSetUnorderedAccessViews`,
`OMSetRenderTargetsAndUnorderedAccessViews` = `NK_HAZARD`, só
encaminha) sobe as duas. CB/sampler/VB/VP/scissor nunca são
desligados por hazard: gravam gen 0 e não sobem geração
nenhuma, então tráfego SRV/RT/UAV não os expulsa. Chamada
pulada não chega ao DXVK, logo também não dispara unbind —
geração só anda em chamada encaminhada capaz de hazard, que
é exatamente quando o estado do DXVK pode ter divergido das
tuplas gravadas.
Invalidadores que faltavam (bloqueantes da revisão):
`*SetConstantBuffers1` (6 estágios, kind novo `NK_CB1`,
reg8) encaminha e derruba só as entradas classe CB do
contexto — a tupla do CB puro não enxerga o estado de janela
firstConstant/numConstants, então CB→CB1→CB idêntico tem que
encaminhar de novo; SRV/sampler/etc. sobrevivem ao CB1.
`SwapDeviceContextState` (troca o estado inteiro) e
`SOSetTargets` (hazard de escrita stream-output) viraram
`NK_STATE_RESET`: encaminham e derrubam todas as entradas
(escalar + array) do contexto, igual ClearState/Execute/
Finish. Release→0 estendido ao cache de array (elemento ou
DSV nomeando o objeto derruba a entrada; guarda ABA igual à
10104).
Excluídos de propósito como dedup (só encaminham +
invalidam): `CSSetUnorderedAccessViews` (contadores
iniciais), `OMSetRenderTargetsAndUnorderedAccessViews`
(misto), `*SetConstantBuffers1`, `SOSetTargets`.
Kill-switch: `HP_COM_DEDUP_ARR=0` (e `HP_COM_DEDUP=0` mestre).
Contadores próprios + log a cada 1M pulos
(`[com-dedup] array skipped ...`).
Arquivos: `runtime/src/hp_boundary.h` (seção 4, cache puro
seqlock), `runtime/src/native_call.c`, `gfx/hp_d3d11.cpp`
(classify; métodos já referenciados no ctx_fast, só mudaram
de kind), `runtime/src/hp_superlog.h` (bucket dos kinds novos).
Teste: `test_com_arr_dedup` no test_boundary (hit/miss por
conteúdo/aux/start/geração/count, poison, invalidação por
elemento/DSV/contexto, seqlock sem tupla rasgada 100k iterações
writer/reader) + `test_com_dedup_integration` novo, que dirige
a sequência exata do native_call.c sobre as primitivas do
header (skip = hit sob gen da classe, forward = gen_forwarded
+ store, CB1 = invalidate_class CB, UAV = bump das duas):
CB→CB1→CB (CB de todos os estágios cai, sampler/SRV
sobrevivem, CB regravado volta a dar hit) e VS+PS SRV
repetido 3 rodadas (ambos hit; RT encaminhado derruba SRV e
não CB/sampler gen 0; SRV re-encaminhado derruba RT; UAV
derruba SRV+RT e não gen 0) PASS ASan+UBSan. O wiring do
classify (gfx) não é compilável no host — conferido por
grep/espelho de kinds, CI é a prova.
Ressalva: `gfx/hp_d3d11.cpp` não compilado local (headers DXVK
preparados ausentes nesta árvore, pré-existente); CI é a prova.

## 3. CS/SRW: instrumentação por lock + spin adaptativo — FEITO

Instrumentação: cada `cs_lock_t`/`srw_t` (continua 1 cache
line, campos nos bytes de padding) ganhou contadores
contended/spin_acq/futex_waits/spin_iters + recursive (CS,
escrito só pelo dono, plain) + endereço guest. Registro de
locks vivos (CS removido no DeleteCriticalSection antes do
free; overflow só perde cobertura do dump). Dump
`[cs-stats]` no snapshot `[sys]` do profiler: totais CS/SRW +
top-3 CS por contenção com endereço guest e budget atual —
a próxima otimização mira um lock nomeado, não média de
família. `HP_CS_STATS=0` silencia o dump E gateia todo
incremento de contador por lock (contended/spin_acq/
spin_iters/futex_waits/recursive, CS e SRW): sair custa um
load relaxado no caminho contendido/recursivo e nenhum RMW
atômico na linha do lock. Os contadores globais `g_spin_*`
pré-existentes (w64_spin_stats) não são gateados — são
anteriores à 10105 e outros consumidores do [sys] os leem.
Spin adaptativo por lock (CS + SRW X/S): budget começa 64
(legado); quem adquire tarde no spin dobra o budget até 512
(latência de wake de futex no Android >> centenas de
iterações com yield-hint quando o dono está rodando); quem
cai pra futex corta pela metade até 16 (dono não vai soltar
já, parar de queimar core little que o dono pode precisar).
Semântica intacta: spin é só atraso antes do mesmo futex.
`HP_CS_SPIN_ADAPT=0` = 64 fixo legado; cap `HP_SPIN32=1`
continua vencendo. Evento/semáforo: spin 256/32 existente
mantido (wait de worker é sincronização de frame, não
contenção de lock; mexer sem dado do [cs-stats] seria chute).
Prova host (stress 4 threads × 50k, ASan+UBSan): adaptativo
futex CS 59 vs 1562 com adapt off na mesma máquina/carga;
budget do lock quente subiu pra 512. Direção, não prova de
celular.
Arquivos: `runtime/src/k32_sync.c`, `runtime/src/core.c`
(chamada do dump, símbolo weak pra harness que inclui core.c
sem k32_sync.c continuar linkando).
Teste: `test_cs_srw_contention` novo (contador exato 200k CS
com recursão sob contenção + 200k SRW X/S) PASS nos modos
adapt on/off.

## 4. Dispatch/fronteira — FEITO (batching do superlog)

Com telemetria ligada (o teste dele), cada fronteira pagava
2–3 `atomic_fetch_add` em linhas compartilhadas (boundary +
slot + bucket COM). Contadores do superlog agora acumulam em
pendentes por thread e flusham a cada 1024 notas (slot com
cache de 2 entradas; fast-mem por 1 MiB; event-fast 256).
Timing amostrado continua imediato. Totais do dump atrasam
<1024 notas/thread — mesma classe de lag já documentada dos
contadores JIT. `HP_SL_BATCH=0` restaura atômico por chamada.
Teste: test_superlog com contagem exata roda em batch=0 +
prova nova de flush (thread nova, batch on, 2048 notas caem
exatas nos globais) PASS.
Rejeitado aqui: fundir owner+state do CS numa palavra atômica
de 64 bits (economiza 1 store relaxado em enter/leave numa
linha já exclusiva pelo CAS — ganho ~1 ciclo, risco de
protocolo futex/ABA real; não vale). LSE já é emitido
(`-march=armv8.2-a` gera casa/swpl/ldadd, conferido com
clang) e HLE_STRIDE=8 já é shift. `pthread_getspecific` nosso
já era cacheado (item 1).

## 5. Scheduler/afinidade — FEITO (A/B sem rebuild)

`HP_WORKER_MASK=<mask>` (G99: `0x3f` = {0..5} little x6,
`0x3c` = {2..5}, `0xfc` = {2..7} = 4 little + 2 big;
doc corrigida na revisão — 0xfc nunca foi "6 little")
sobrescreve o placement de guest workers
pra A/B sem rebuild: intersectado com a máscara original
(cpuset da ROM nunca alarga), interseção vazia mantém
irrestrito, `HP_AFFINITY=0` continua vencendo, log
`[affinity] ... worker_mask=... result=...` por thread.
Sem env = comportamento exato de antes (HP_TOPO segue como
estava). Sem SCHED_FIFO, sem mudança de nice. Default de
máscara NÃO mudou: sem baseline OFF medido, trocar default
seria chute; o env + [cs-stats]/[sys] dão o dado pra decidir.
Arquivo: `runtime/src/core.c`.

## 6. Memória — REJEITADO com prova (nada a fazer no quente)

Varredura: caminho quente de fronteira/COM não aloca
(native_call.c sem malloc; w64_jit.c só calloc de SeCpu 1x/
thread e expansão TLS rara). Scratch de conversão já existe
(hp_wave4), pool de arquivos já existe. Major faults/swap do
log são do working set do jogo+DXVK, não de alocação nossa;
madvise perigoso continua fora. Nenhuma mudança.

## 7. JIT/TSO exato — item 1 é o item JIT; TSO intocado

Nenhuma relaxação de TSO, nenhuma math aproximada, nenhum
branch de alinhamento removido: sem prova de segurança nova,
não entrou. LDAPR mode 4 opt-in segue exatamente como estava.

## 8. DXVK config — REJEITADO com prova (já aplicado)

Conf já emite relaxedBarriers, maxFrameLatency, framePace,
minSwapchainLatency, enableGraphicsPipelineLibrary,
gplAsyncCache, numCompilerThreads, maxFeatureLevel,
maxTessFactor, hideNvidiaGpu, tearFree, floatControls etc.
(android_main.c). Chave segura nova sem evidência de ganho =
menu tweak; não entrou. Defaults DXVK 3.2.1 + FristOneRR
intactos, samplerLodBias=0.00/useEarlyDiscard=False intactos.

## Regras duras conferidas

5 flags OFF não reativadas (W64_JIT_DEEP, W64_JIT_DIRECT_LINK,
HP_NEON_COPY, HP_DIRCACHE, HP_IO_CACHE — direct-link segue
atrás do gate jit-deep existente, só ganhou o slot), cache
re2jit-v8 intocado, sem ResizeBuffers/resolução/swapchain/
re7.exe, sem framegen, sem relaxar TSO, sem math aproximada,
DXVK/driver default intactos, nenhuma UI nova (sem strings).
Versão 1.0.33-aot.1/code 10105 em android/app/build.gradle.kts.

## Verificação (host; sem SDK Android local)

- `cargo test --release` (jit): 49 passed (inclui teste do slot).
- `tools/test_boundary.c` PASS ASan+UBSan em 6 modos: normal,
  `HP_CS_STATS=0` (contadores por lock zerados, recursive=0,
  sem linha [cs-stats]; ligado: recursive=196 exato),
  `HP_CS_SPIN_ADAPT=0`, `HP_NEON_COPY=0 HP_SYM_CACHE=0`,
  `HP_HLE_EXTRA=0`, `HP_CS_STATS=0 HP_CS_SPIN_ADAPT=0`.
  Inclui array dedup + integração CB→CB1→CB / VS+PS SRV +
  stress contenção novos.
- Regressão PASS: test_event_fast, test_lock_core (2 modos),
  test_superlog (contagem exata batch=0 + prova de flush),
  test_wave13, test_guest_sample.
- Compilação gnu11 -O2 de runtime/src/*.c: 32 OK (vorbis.c
  fora: third_party/stb ausente, pré-existente); w64_jit.c com
  W64_LAZY_JIT OK.
- `gfx/hp_d3d11.cpp` não compilado local (headers DXVK
  ausentes, pré-existente); nomes de método já existiam no
  arquivo. CI é a prova quando subir.
- `tools/audit_clean_tree.py`: árvore não é repo git (mesmo
  comportamento de antes).

## Arquivos

Editados: `jit/src/cpu.rs`, `jit/src/arena.rs`, `jit/src/lib.rs`,
`jit/src/memory.rs`, `runtime/src/w64_jit.c` (incl. propagação
do L1 aninhado), `runtime/src/hp_boundary.h` (classes +
gerações direcionais + invalidate_class + doc),
`runtime/src/native_call.c` (kinds 36/37, gen_srv/gen_rt,
CB1/SO/Swap), `gfx/hp_d3d11.cpp` (classify idem),
`runtime/src/hp_superlog.h` (buckets 36/37),
`runtime/src/k32_sync.c` (gate HP_CS_STATS nos contadores),
`runtime/src/core.c` (doc máscara), `tools/test_boundary.c`
(integração + gate), `tools/test_superlog.c`,
`android/app/build.gradle.kts` (1.0.33-aot.1/10105).
Novo: este relatório.

## Teste único sugerido no celular (quando ele mandar subir)

Instalar por cima, confirmar 1.0.33-aot.1, DXVK 3.2.1 +
FristOneRR, telemetria ligada, TSO ligado, ~10 min área
pesada/jantar, mandar log. Conferir: `[jit] dispatcher L1 in
SeCpu on`, `[com-dedup] array skipped ...`, `[cs-stats]`
(top CS + futex vs spin_acq), libc_other do sampler caindo
(item 1), FPS honesto vs 10104, sem regressão visual (textura/
RT errados denunciariam dedup de array). Isolar sem rebuild:
`HP_JIT_L1_SECPU=0`, `HP_COM_DEDUP_ARR=0`,
`HP_CS_SPIN_ADAPT=0`, `HP_SL_BATCH=0`. A/B opcional depois,
um por vez: `HP_WORKER_MASK=0x3f` (little x6) vs `0x3c`
({2..5}) vs `0xfc` ({2..7}) vs sem env.
