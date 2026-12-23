# Fronteira segura 10104 — 1.0.32-aot.1/code 10104 (local, NÃO subido)

Programador (um programa, outro revisa depois). Tudo numa build só,
implementado um item por vez. Nada subido/commitado/dispatchado.
Sem promessa de FPS: cada item é equivalência provada + menos
fronteira/custo por chamada; ganho real só o teste no celular diz.

## O que já existia (revisado, não duplicado)

Quase tudo já tinha fast path no bridge SeCpu (`se_hle_fast`):
memset/memcpy/memmove/memcmp, sqrtf/sqrt e demais libm, Enter/
Leave/TryEnter CS, Acquire/Release SRW, Wake CV, GetCurrentThreadId,
TlsGet/Set, FlsGet/Set, Get/SetLastError, QPC/QPF/tick, eventos/
semáforo (10103), COM REG4/REG8 com cache de kind L1+L2
(`native_call.c`/`hp_d3d11.cpp`). CS já era recursiva sem CAS
(owner-check primeiro) e SRW já era atômica+futex. Export de módulo
lifted já era busca binária. Os itens abaixo são só os buracos
reais encontrados nessa revisão.

## 1. Cache GetCurrentThreadId/Tls — ponteiro TEB cacheado

`GetCurrentThreadId` chamava `w64_thread_id()` (cross-TU + load
`__thread w64_teb` + load TEB); TlsGet/Set e Get/SetLastError
idem via `w64_teb`/`w64_set_last_error()`. Agora o bridge lê
`SeCpu.gs_base` (gravado por `sync_w64_to_se` a cada entrada de
dispatch, callbacks aninhados inclusos; nada no JIT escreve
gs_base) e acessa TEB_TID/TLS slots/last-error direto. Só o
ponteiro é cacheado, nunca o conteúdo: escrita guest via gs: em
TLS/last-error continua visível. gs_base=0 cai no helper antigo
exato. Arquivo: `runtime/src/w64_jit.c` (`se_teb`/`se_tid`).

## 2. sqrtf/sqrt exato — instrução de hardware

Era chamada libm (PLT + branch de errno; build é -O3 ThinLTO sem
`-ffast-math`/`-fno-math-errno`). Agora `fsqrt` AArch64 /
`sqrtss`/`sqrtsd` x86-64 via `hp_bnd_sqrtf_exact`/
`hp_bnd_sqrt_exact` (`runtime/src/hp_boundary.h`, novo), IEEE
corretamente arredondado. Prova no host: 2M padrões aleatórios +
especiais (-0, subnormal, inf, NaN, negativo) bit-idênticos ao
libm (payload NaN: 0 divergências). Errno guest e flags MXCSR já
não eram escritos nem pelo fast nem pelo slow — sem mudança
visível. Slow CRT (`ue5_compat.c` m_sqrt_/m_sqrtf_) usa o mesmo
helper, fast e slow não divergem. Escrita do xmm0 sem memset 16.

## 3. CriticalSection rápida recursiva

Já era owner-check sem CAS. Buracos fechados: (a) tid vinha de
`w64_thread_id()` por chamada — agora o bridge passa `se_tid(sc)`,
slow passa `w64_thread_id()`, mesma semântica; (b) enter/tryenter
recursivo reescrevia OwningThread (store na linha de cache do CS
guest) — agora só escreve na primeira entrada, igual ao
RtlEnterCriticalSection; RecursionCount continua espelhado sempre.
Slow TryEnter passou a chamar o mesmo helper compartilhado.
Cache de ponteiro cs→lock por thread foi REJEITADO: Delete+reinit
no mesmo endereço deixaria ponteiro velho (use-after-free); o load
acquire de `cs_lock_of` fica. Arquivos: `k32_sync.c`, `w64_jit.c`.

## 4. memset/memcpy/memmove pequenos

Fast path só inlineava 4/8/16 B; outros tamanhos ≤16 caíam em
chamada libc, e memset ≤16 sempre libc. Agora 1..16 B inline com
head/tail sobrepostos estritamente dentro do range, todos os
loads antes dos stores (semântica memmove exata mesmo com
overlap; o teste antigo `dst-src>=len` admitia overlap dst<src em
memcpy libc p/ tamanhos ≠4/8/16). Implementado em
`hp_boundary.h`, ligado dentro de `hp_w13_memcpy/memmove/memset_ex`
— vale p/ fast path e p/ ucrt slow. NÃO é NEON: funciona com
`HP_NEON_COPY=0` (flag suspeita de tela preta continua OFF e
respeitada; médio 17..4096 continua como estava).

## 5. Resolver símbolo desconhecido

`w64_find` varria o registry inteiro (~1500 strcmp) a cada
chamada e `w64_hostfn_named` varria todos os slots com strcmp;
símbolo desconhecido sondado repetido pagava as duas varreduras +
uma linha de log por sonda. Agora cache positivo E negativo
(1024 entradas, chave = tag NULL-vs-presente + dll normalizada
igual ao dll_eq + nome exato, sentinel cacheado), carimbado com `g_nreg`: registry
cresceu → entrada recomputa, registro tardio nunca fica escondido
atrás de negativo velho (testado). Mutex folha, nunca segurado
durante scan. `HP_SYM_CACHE=0` restaura os scans exatos.
GetProcAddress desconhecido loga uma vez por (dll,nome);
W64_TRACE continua logando tudo. Arquivos: `core.c`, `k32_misc.c`.

## 6. COM redundante seguro

Dedup de setters escalares/ponteiro cujo estado inteiro é a tupla
de argumentos, chave (contexto, método), seqlock sem leitura
rasgada (fence seq_cst após o seq ímpar nos 3 writers — store,
invalidate_ctx, invalidate_obj; release sozinho não impedia as
escritas da tupla de reordenarem antes do seq ímpar), colisão só
evicta (miss seguro):
IASetInputLayout, IASetPrimitiveTopology, RSSetState,
OMSetDepthStencilState, SetPredication, IASetIndexBuffer,
VS/PS/GS/HS/DS/CSSetShader (só pula com count de class instances
= 0; com instances encaminha e envenena o slot), OMSetBlendState
(fator comparado por conteúdo, NULL = {1,1,1,1}).
Fora, de propósito: setters de array (SRV/CB/samplers/VB/RT/
viewports/scissors) — conteúdo muda atrás do mesmo ponteiro.
Invalidação: ClearState/ExecuteCommandList/FinishCommandList
derrubam as entradas do contexto; Release com retorno 0 derruba
entradas que nomeiam o objeto como contexto ou argumento ligado
(guard ABA; objeto ligado não morre sendo o último valor sem um
desses eventos, pois o DXVK segura referência enquanto ligado).
Release ganhou kind próprio (vt[2]); AddRef/QI inalterados.
`HP_COM_DEDUP=0` encaminha tudo como antes. Contadores + log a
cada 1M pulos; superlog conta as chamadas guest nos kinds novos
(bucket reg4). Arquivos: `native_call.c`, `gfx/hp_d3d11.cpp`,
`hp_superlog.h`, cache puro em `hp_boundary.h`.
Ressalva: mesmo contexto+método de 2 threads ao mesmo tempo está
fora do contrato D3D11 (immediate é single-thread, deferred é
por thread); mesmo assim o pior caso é um set idêntico pulado ou
repetido, nunca tupla rasgada (testado com writer/reader).

## 7. SRW só se seguro

Acquire/Release já eram fast. Faltava TryAcquire: kinds novos
`W64_HLE_FAST_TRY_ACQ_SRW_X/S` (+ aliases RtlTryAcquireSRWLock*)
chamando helpers compartilhados `w64_srw_try_lock_x/s_fast`; slow
usa os mesmos helpers, semântica não diverge (writer-preference
wwait espelhada). Mesma classe sempre-ligada do Acquire/Release
existente. Arquivos: `w64.h`, `core.c`, `k32_sync.c`, `w64_jit.c`.

## 8. Math aproximada — rejeitada com prova

Sem kill-switch porque não entrou. Prova medida no host
(`tools/test_boundary.c`): rsqrt clássico (bit hack + 1 Newton),
sqrt(x) ≈ x·rsqrt(x), sobre ~1M floats positivos normais:
**990871/992107 (99,9%) resultados diferem em bits** do sqrtf
exato, máx 28403 ulp. Qualquer aproximação desse tipo muda
resultado visível ao guest em praticamente toda chamada; sin/cos/
pow aproximados têm o mesmo problema. Libm exata + fsqrt de
hardware ficam.

## Arquivos

Novos: `runtime/src/hp_boundary.h`, `tools/test_boundary.c`,
este relatório.
Editados: `runtime/src/w64_jit.c` (gs_base, mem, sqrt, CS/SRW
cases), `runtime/src/k32_sync.c` (CS tid/mirror, SRW try),
`runtime/src/core.c` (classify TrySRW, cache de símbolos),
`runtime/src/k32_misc.c` (log desconhecido 1x),
`runtime/src/hp_wave13.h` (small inline), `runtime/src/w64.h`
(kinds novos no fim), `runtime/src/native_call.c` (dedup),
`runtime/src/hp_superlog.h` (bucket), `runtime/src/ue5_compat.c`
(sqrt slow exato), `gfx/hp_d3d11.cpp` (classify dedup/reset/
release), `android/app/build.gradle.kts` (1.0.32-aot.1/10104).
Regras duras intactas: nenhuma flag suspeita reativada
(W64_JIT_DEEP/DIRECT_LINK, HP_NEON_COPY/DIRCACHE/IO_CACHE),
TSO/resolução/swapchain/ResizeBuffers/re7.exe intocados,
samplerLodBias=0.00/useEarlyDiscard=False intocados, cache
re2jit-v8 intocado, DXVK/driver default intocados.

## Verificação (host; sem SDK Android local)

- `tools/test_boundary.c` PASS ASan+UBSan em 3 modos: normal,
  `HP_NEON_COPY=0 HP_SYM_CACHE=0`, `HP_HLE_EXTRA=0`. Cobre:
  small mem 0..64 B + overlap shift -32..32 + guard bytes;
  sqrt exato 2M aleatórios + especiais; prova approx acima;
  CS recursiva 3x + tryenter outra thread falha/ok + mirrors;
  SRW try X/S + slow concorda + classify/aliases; TID/TLS TEB;
  sym cache positivo/negativo/api-ms/registro tardio/sentinel
  estável + NULL (curinga) vs dll vazia/".dll" nos dois sentidos
  sem envenenar (w64_find e w64_hostfn_named; hits 210, neg 205
  no teste); COM dedup hit/miss/
  fator/invalidações/seqlock sem tupla rasgada (200k iterações).
  O teste pegou 1 bug real antes da entrega (slot_out não setado
  em entrada existente do sym cache) — corrigido e retestado.
- Regressão PASS: test_event_fast (extra on/off), test_lock_core,
  test_superlog, test_wave13 (normal e NEON/DIRCACHE off),
  test_guest_sample.
- Compilação gnu11 -O2 de runtime/src/*.c + eh64.c: 33 arquivos
  OK (vorbis.c fora: third_party/stb ausente, pré-existente);
  w64_jit.c com W64_LAZY_JIT OK (2 warnings pré-existentes).
- asm fsqrt AArch64 conferido com clang --target=aarch64
  (freestanding): emite `fsqrt s0,s0` / `fsqrt d0,d0`, sem call.
  Sem sysroot aarch64 local p/ compilar as TUs inteiras.
- `gfx/hp_d3d11.cpp` não compilado local: headers DXVK preparados
  ausentes nesta árvore (pré-existente); todos os nomes de método
  da tabela dedup já eram referenciados no arquivo (ctx_fast),
  só mudaram de kind. CI é a prova quando subir.
- `tools/audit_clean_tree.py`: falha por não ser repo git nesta
  árvore (exit 128), não por conteúdo — mesmo comportamento de
  antes.
- cargo test jit: não rodado, jit/ não foi tocado.

## Correção dos 2 bloqueantes da revisão (programador, local)

Só estes dois, nada mais mexido, nada subido:

1. **Fence seq_cst no seqlock COM** (`runtime/src/hp_boundary.h`):
   os 3 writers (`hp_bnd_com_store`, `hp_bnd_com_invalidate_ctx`,
   `hp_bnd_com_invalidate_obj`) ganharam
   `atomic_thread_fence(memory_order_seq_cst)` logo após o store
   do seq ímpar e antes das escritas plain da tupla. O store
   release sozinho não impede essas escritas de reordenarem
   (compilador/ARM store-store) para antes do seq ímpar, o que
   deixaria um leitor aceitar tupla rasgada sob o seq par velho.
   São os únicos writers (native_call.c só chama os helpers).
2. **Chave do sym cache distingue NULL de dll vazia**
   (`runtime/src/core.c`, `sym_key`): NULL (curinga no scan,
   casa qualquer dll), `""` e `".dll"` (normalizam p/ vazio, só
   casam entrada sem dll) geravam a mesma chave `"\0nome"` — um
   positivo/negativo cacheado de um envenenava o outro. A chave
   agora leva 1 byte de tag (`'N'` NULL vs `'D'` presente) antes
   da dll normalizada; `""`/`".dll"` continuam a mesma chave
   entre si, como no scan. Teste novo em `tools/test_boundary.c`
   cobre os dois sentidos (vazio→NULL e NULL→vazio) em
   `w64_find` e `w64_hostfn_named`.

Reverificação após a correção: `test_boundary` PASS ASan+UBSan
nos 3 modos (normal; `HP_NEON_COPY=0 HP_SYM_CACHE=0`;
`HP_HLE_EXTRA=0`) e regressões PASS: test_event_fast (extra
on/off), test_lock_core, test_superlog, test_wave13 (normal e
NEON/DIRCACHE off), test_guest_sample.

## Teste único sugerido no celular (quando ele mandar subir)

Instalar por cima, confirmar 1.0.32-aot.1, DXVK 3.2.1 +
FristOneRR, telemetria ligada, ~10 min área pesada/jantar, mandar
log. Conferir no log: `[com-dedup] on` + linha de pulos,
`[sym] resolution cache on`, sem regressão visual (shader/blend/
depth errados denunciariam dedup), FPS honesto vs 10103. Se algo
estranho: `HP_COM_DEDUP=0` e `HP_SYM_CACHE=0` isolam os dois
itens novos de maior superfície sem rebuild.
