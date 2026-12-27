# CORREÇÕES 10107 — 1.0.35-aot.1 / code 10107 (local, NÃO subir sem "sobe" explícito)

Data: 2026-12-27. Implementador: agente 1 (revisão de outro agente pendente,
seção "Revisão" no final). Árvore de trabalho:
`~/workspace/re7-correcoes-10107` (cópia `cp -a` de
`~/workspace/re7-tso-10102`, symlink `third_party` preservado; a original
não foi alterada). Base: auditoria
`~/workspace/re7-auditoria-20261227/RELATORIO.md` **incluindo** a revisão
independente — as 4 correções reprovadas como escritas (M1 trylock, B3 teto
de alinhamento, H2 sonda 0–2, M5 teto fixo) foram aplicadas só na forma
segura aprovada, e os ajustes menores do revisor foram seguidos item a item.
Nada foi commitado, pushado ou disparado. Nenhum ganho de FPS é prometido;
nenhuma melhoria nova foi ligada por padrão (critério de ms).

Versão: `versionCode = 10107`, `versionName = "1.0.35-aot.1"` em
`android/app/build.gradle.kts:71-72` (histórico no comentário; nenhum outro
lugar da árvore carregava a versão — conferido por grep). 10100–10106 não
reutilizados.

## Bugs confirmados B1–B9 — todos aplicados

### B1 — SubmitThreadpoolWork travava se a thread não nascesse — APLICADO
- Novo helper único `spawn_detached_thread` (`runtime/src/k32_sync.c:2517`):
  thread sempre detached, `pthread_attr_destroy` sempre, retorno checado e
  logado com o nome do site.
- `SubmitThreadpoolWork_` (`k32_sync.c:3253`): em falha de criação,
  decrementa `pending` sob o mutex e dá broadcast — o wait nunca mais espera
  uma thread que não existe. O callback é descartado (logado); congelar o
  jogo seria estritamente pior.
- Sites irmãos estendidos (ressalva do revisor):
  `RegisterWaitForSingleObject_` (`k32_sync.c:3170`) e
  `CreateTimerQueueTimer_` (`k32_sync.c:3204`) não chamam mais
  `pthread_detach` em `th` não inicializado; em falha retornam 0,
  `*out = 0`, `ERROR_NOT_ENOUGH_MEMORY`, objeto liberado. `calloc` checado
  nos dois. Mesmo padrão aplicado ao dispatcher de waitable timers
  (`k32_sync.c:3093`, mesma classe: detach em `th` não inicializado; em
  falha `g_wtim_started` volta a 0 e a próxima chamada tenta de novo).
- Regressão: `tools/test_audit_10107.c` força `pthread_create` a falhar
  (interposição por macro) e prova que o wait retorna e `pending == 0`.

### B2 — CreateThreadpoolTimer ignorava calloc/pthread_create; thread nunca joined/detached — APLICADO
- `CreateThreadpoolTimer_` (`k32_sync.c:2597`): `calloc` checado (NULL →
  retorna 0 + `ERROR_NOT_ENOUGH_MEMORY`), spawn via helper **detached**
  (ressalva do revisor: join no close poderia travar se o close viesse de
  dentro do próprio callback; o fechamento cooperativo via `closing` fica).
  Em falha de spawn, mutex/cond destruídos e objeto liberado. Campo `th`
  removido da struct (não era mais usado).
- `CreateThreadpoolWork_` (`k32_sync.c:3243`): `calloc` checado (site irmão
  citado pelo revisor). `CreateThread_` também ganhou checagem de `calloc`
  e, em falha de criação, libera `t` e seta last-error (antes vazava `t`).
- `CloseThreadpoolWork_` continua no-op de propósito (seguro contra
  use-after-free; vazamento por objeto já era conhecido e não foi mexido).

### B3 — Overflow de tamanho nos alocadores do guest — APLICADO (sem teto de alinhamento)
- `heap_alloc`/`heap_realloc` (`k32_sync.c:194,243`):
  `n > SIZE_MAX - HHDR - 64` → NULL.
- `scalable_malloc_`/`scalable_realloc_` (`runtime/src/ucrt.c:28,47`):
  mesma guarda; no realloc o bloco antigo é mantido, como manda a semântica
  de falha de realloc.
- `u_aligned_malloc_` (`runtime/src/ue5_compat.c:907`): só guarda de
  overflow (`sz > SIZE_MAX - extra`) + validação de potência de dois já
  existente. **Sem teto de 4096** (reprovado pelo revisor): alinhamento
  grande legítimo continua permitido e simplesmente falha no `malloc` se
  insatisfazível.
- Regressão: harness prova `SIZE_MAX-8`/`SIZE_MAX` → NULL e bloco antigo
  intacto após realloc gigante.

### B4 — Semáforo: overflow e clamp no lugar da falha do Windows — APLICADO
- `sem_post_fast` (`k32_sync.c:1350`) calcula em 64 bits e recebe modo
  guest/interno. Caminho guest (`w64_sem_release_fast`): `prev + add > max`
  → retorna 0 **sem mudar a contagem nem o prev-out**, last-error
  `ERROR_TOO_MANY_POSTS` (298). `SignalObjectAndWait_` idem: falha com
  `WAIT_FAILED` sem esperar.
- Caminho interno +1 (`w64_sem_release`, DXVK/host) mantém o clamp antigo:
  nunca passa a falhar silenciosamente (ressalva do revisor). O rollback do
  `WaitForMultipleObjects` (all) também é interno/clamp.
- Criação guest validada (`create_semaphore_guest`, `k32_sync.c:1643`):
  inicial < 0, máximo ≤ 0 ou inicial > máximo → 0 +
  `ERROR_INVALID_PARAMETER`. Criação interna (`w64_sem_create`) nunca
  falha: máximo ≤ 0 (que no código antigo significava "sem clamp") vira
  `INT32_MAX`, inicial clampado em `[0, max]` — comportamento do DXVK
  preservado.
- `tools/test_event_fast.c` atualizado: o teste que fixava o clamp agora
  fixa a falha Windows (contagem e prev-out intactos).
- Regressão no harness: `add = INT32_MAX`, criações inválidas, clamp
  interno, máximo interno 0.

### B5 — Importação ZIP/SAF sem teto de tamanho descomprimido — APLICADO
- `GameImporter.copy` (`GameImporter.java:413`) recebe tamanho esperado +
  flag de conhecido e impõe dois tetos **durante** a cópia, antes de cada
  escrita: (1) tamanho declarado, quando conhecido — ZIP sempre declara;
  SAF só quando o provedor informa > 0 (ressalva do revisor: provedor
  legítimo pode não informar); (2) teto duro de espaço livre sempre:
  `FREE_RESERVE_BYTES` (500 MiB, a mesma reserva da pré-checagem) tem que
  sobrar. Stream curto/truncado (`written != expected`) também aborta.
  `.part` é apagado em toda falha (antes ficava no disco).
- Diretório central: tamanhos zip64 negativos (`csz`/`usz`/`loff`,
  `cdEntries`/`cdOff`) rejeitados (`GameImporter.java:239,273`); somas
  `need`/`total` saturantes (sem overflow de `long`); tamanho SAF
  negativo/ausente vira "desconhecido" (0), não entra negativo na soma.
- Strings novas nos 5 locales: `imp_copy_size_mismatch`,
  `imp_copy_low_space`.
- Sem teste de host executado: não há `javac` neste host (ver Testes). A
  lógica é revisão de código + XML validado; o CI é a prova de compilação.

### B6 — CriticalSection: tid 0 entrava sem travar — APLICADO
- `cs_enter` (`k32_sync.c:687`) e `cs_tryenter`: caminho recursivo exige
  `me != 0`. Com tid 0 a thread disputa o CAS de verdade.
- Regressão no harness: tid 0 adquire (`state == 1`), segundo tryenter
  tid 0 falha, recursivo normal intacto.

### B7 — Scanner vazava tabela de regiões; candidato truncado aceito — APLICADO
- `collect_regions` (`runtime/src/hp_scan.c:152`) reusa a tabela entre
  retries da marca 1 (aloca uma vez, `g_nregions` zerado antes de
  reencher; caminho de overflow não libera mais a tabela).
- `scan_filter` (`hp_scan.c:491`) confere `st_size % sizeof(record) == 0`
  antes de filtrar: arquivo truncado no meio de um registro aborta e
  mantém o arquivo anterior, sem rename por cima.
- `tools/test_cheat_scan.c` continua PASS.

### B8 — realloc sem checagem — APLICADO em todos os sites (capacidade só após sucesso)
- Arena (`k32_sync.c:163`): em falha, a run liberada é perdida (páginas já
  punched), lista antiga válida, log. O `malloc` inicial da free-list
  também é checado: sem lista, arena desliga e cai para heap normal.
- Views (`runtime/src/k32_file.c:772`): em falha, munmap + retorna 0 +
  last-error.
- Registry ×4 (`runtime/src/win_extra.c:452`): helper único
  `reg_reserve_one`; cada chamador falha a operação sem escrever fora da
  capacidade (`reg_load` libera k/n/d e para; `reg_set` retorna
  `ERROR_NOT_ENOUGH_MEMORY`; default/force retornam logando).
- Vorbis (`runtime/src/vorbis.c:144`): buffer/cap antigos mantidos em
  falha; `calloc` do wrapper também checado (fecha o stb e libera).
- INI (`runtime/src/ue5_compat.c:1637`): helpers `ini_reserve`/
  `ini_appendf` — toda escrita no buffer de saída reserva antes, então
  `snprintf` nunca trunca nem `opos` passa da capacidade (o código antigo
  somava o comprimento que o `snprintf` *teria* escrito, sem checar);
  OOM em qualquer ponto falha a chamada sem tocar o arquivo em disco
  (cleanup único `ini_oom`). `malloc` da linha também checado.
- Regressão no harness: free-list da arena com realloc forçado a falhar.

### B9 — OOM virava deref de NULL — APLICADO (log+abort, sem w64_fatal)
- `oom_abort` (`k32_sync.c:37`): loga a causa e aborta. Usado em
  `cs_lock_of` (`:676`), `srw_of` (`:864`), `cond_of` (`:881`) e
  `wobj_alloc` (`:1327`), destravando o mutex de init antes onde havia.
  `w64_fatal` não foi usado porque exige `CPU*` que esses alocadores não
  têm (ressalva do revisor). Não há chamador que possa se recuperar: o
  objeto é requisito para prosseguir; abort com causa no log é melhor que
  SIGSEGV sem contexto.
- Sem regressão de host (forçar falha simultânea de `posix_memalign` +
  `calloc` exigiria interposição dos dois; o caminho é revisão de código).

## Hipóteses H1–H7

### H1 — Dedup COM chaveado por endereço de função — APLICADO (slot na chave + fold detectado)
- Classify codifica o índice do slot do vtable no byte alto do kind para
  kinds dedup (`gfx/hp_d3d11.cpp:720`); `com_dedup_key`
  (`runtime/src/native_call.c:571`) dobra o slot no byte alto da chave do
  cache (escalar e array). Dois métodos distintos nunca compartilham
  entrada, mesmo com o mesmo endereço.
- Ponto que a forma sugerida sozinha não cobria: se o linker dobrar dois
  métodos para o mesmo endereço, a classificação por endereço encontra o
  primeiro slot para os dois — então `probe_ex` conta quantos slots da
  tabela têm aquele `fn`; com mais de um, o método **nunca pula**
  (downgrade para forwarding `NK_REG4`/`NK_REG8`; fold cross-base vira
  `NK_STATE_RESET` quando todas as formas são reg4 — forward + invalida —
  ou `NK_GENERIC` quando há forma reg8; kinds não-skip de mesmo base —
  state reset/hazard/CB1 — mantêm o kind, pois os dois métodos dobrados
  pedem a mesma invalidação). Log uma vez por método dobrado.
- Byte alto do kind: subclass do superlog só existe para
  REG4/REG8/GENERIC; `hp_sl_com_bucket` (`runtime/src/hp_superlog.h:91`)
  ignora o byte alto nos bases dedup. Slot > 255 também degrada para
  forwarding em vez de truncar.
- Regressão em `tools/test_boundary.c`: mesmo `fn`, slot diferente = miss.

### H2 — probe() lia vtable além do objeto — APLICADO na forma QI-primeiro
- `probe_ex` (`gfx/hp_d3d11.cpp:153`): `QueryInterface` primeiro (slots
  0–2, que todo COM tem), identidade confirmada, só então lê o vtable —
  que é o vtable da interface confirmada, índices sempre dentro dos
  limites. A sonda limitada a 0–2 sem QI (reprovada) não foi usada.
  Classify roda uma vez por endereço de método; o QI/Release extra por
  probe não é caminho quente.
- `gfx/hp_d3d11.cpp` não compila no host (headers DXVK ausentes,
  pré-existente); prova de build é o CI.

### H3 — Handle stale pode operar no objeto novo do mesmo slot — NÃO APLICADO (registro)
Sem correção, como a auditoria e a revisão concluíram: é em grande parte a
semântica de handle do próprio Windows com uso incorreto do guest, e
geração no handle mudaria a ABI guest. Suspeito nomeado se um dia houver
sintoma de "evento errado acordou".

### H4 — Re-inicializar SRW/CV/CS por cima órfã o lock antigo — NÃO APLICADO (registro)
Sem correção: uso inválido também no Windows; re-inicializar lock
desbloqueado continua seguro (lock novo, estado limpo) ao custo do
vazamento conhecido.

### H5 — Atualização na variante AOT sem asset — APLICADO (mensagem clara, sem risco ao auto-update)
- Novo `ErrorKind.NO_APK_FOR_VARIANT` (`AppUpdater.java:105`): quando a
  release tem APK só da outra variante, a checagem manual mostra "Latest
  release has no update for this variant; nothing to install"
  (`err_update_no_apk_variant`, 5 locales; `Launcher.java:7059`) em vez do
  genérico "no APK". Sem APK nenhum, o erro antigo continua. Nenhuma
  lógica de seleção/download/instalação mudou — só a classificação do
  erro. O conteúdo da release ao vivo continua não verificado localmente.

### H6 — Override por propriedade de debug + detalhe NaN — APLICADO (só o detalhe)
- O override por propriedade continua por desenho (bisect, aparece no log
  de valores efetivos) — não mexido.
- Detalhe NaN corrigido: helper único `dxvk_sampler_lod_bias`
  (`android/native/android_main.c:208`) substitui as 8 cópias;
  `HP_DXVK_SAMPLER_LOD_BIAS=nan`/`inf`/inválido cai para o default travado
  0.00 em vez de emitir `samplerLodBias = nan` no conf. Default continua
  0.00, clamp −2.0..1.0 igual.
- Teste de host do helper extraído: unset/nan/inf/−inf/junk → 0.0;
  0.5 → 0.5; 5 → 1.0; −5 → −2.0. PASS.

### H7 — Caches de env `static int on = -1` sem atomic — NÃO APLICADO (registro)
Sem varredura, como aprovado: benigno na prática, e o padrão não foi
copiado para código novo (o opt-in do M1 usa `_Atomic` com CAS, igual aos
gates existentes).

## Melhorias M1–M5

### M1 — Record do dedup sob mutex global — APLICADO só opt-in, forma segura
- `HP_COM_DEDUP_TRYLOCK=1` (exato, `hp_sched_env_on`; default OFF =
  comportamento 10104, record bloqueante). Ligado: record **normal** que
  não pega o mutex na hora é descartado **e o epoch do cache sobe**
  (`runtime/src/native_call.c:535`, campo `epoch` em
  `runtime/src/hp_boundary.h:173`), então a entrada velha que ele
  substituiria nunca mais acerta — descartar sem isso deixaria um hit
  velho vivo depois que o estado mudou (o problema que o revisor apontou
  no poison vale, em menor grau, para o record normal também). Record de
  **poison** (shader com class instances) sempre bloqueia, nunca é
  descartado. Contador de records descartados logado a cada ~1M, para a
  medição pelo critério de ms. Nenhum ganho é afirmado; sem log provando
  ms menor, não vira padrão. Record do dedup array continua bloqueante
  (já é opt-in default OFF).
- Regressão em `tools/test_boundary.c`: entrada de epoch velho não acerta.

### M2 — Mirror guest do CriticalSection — NÃO APLICADO
Proposta gated em medir a fração recursiva primeiro (`HP_CS_STATS=1` numa
sessão de telemetria já planejada). Sem esse número, nada muda — e o risco
nomeado (guest ler `RecursionCount` velho no meio da recursão) continua
sem ser descartado.

### M3 — Atomics de gate no spin — APLICADO (limpeza provadamente neutra)
- `spin_budget_get` (`k32_sync.c:569`) lê `spin_adapt_on()` e
  `spin_limit(64)` uma vez cada (antes `spin_limit` era lido até duas
  vezes por enter contendido). Os dois valores são imutáveis após o
  primeiro parse, então o budget retornado é idêntico em todos os casos —
  neutro por construção, sem alegação de ganho. `cs_stats_on()` continua
  uma leitura relaxada no caminho contendido/recursivo (remover mudaria o
  gate; não foi mexido).

### M4 — Superlog cobra atômico por chamada na telemetria — NÃO APLICADO
Nenhuma mudança de padrão, como a auditoria propôs: `HP_SL_BATCH=1` isola
o item numa sessão já planejada, um item por vez. Sem pedido de teste novo.

### M5 — ModManager sem checar espaço livre — APLICADO (espaço livre menos reserva, sem teto fixo)
- `ModManager.install` (`ModManager.java:296`): teto = espaço utilizável
  do filesystem do overlay − reserva de 500 MiB (a mesma do importador),
  checado antes de cada escrita; aborta apagando o temporário (rollback
  já existia). **Sem teto fixo de tamanho** (reprovado): mod legítimo
  maior que qualquer patch oficial continua aceito se couber. Espaço
  utilizável 0 = desconhecido em alguns filesystems: aí só vale cap
  explícito (overload de teste).
- `Launcher.importMod` (`Launcher.java:6303`): quando o provedor informa
  o tamanho, recusa antes com mensagem localizada
  (`status_mod_low_space`, 5 locales); o cap durante a cópia cobre
  tamanho desconhecido/mentiroso.
- Regressão em `tools/TestModManager.java`: cap explícito de 1024 bytes
  contra mod de 4096 → rejeita, sem patch nem temporário restantes.
  (Não executado: sem `javac` no host — ver Testes.)

## Hard rules — intactas
- ResizeBuffers/resolução/swapchain/`re7.exe`: não tocados (o único diff em
  `gfx/hp_d3d11.cpp` é classify/probe).
- 5 flags de tela preta OFF: não tocadas. Cache `re2jit-v8`: não tocado
  (nenhum arquivo do JIT mudou). TSO opt-in default OFF: não tocado.
  Opt-ins 10106 só com `=1`: não tocados; o opt-in novo do M1 segue a
  mesma convenção exata. Cheats `writes=off`: não tocado (scanner continua
  somente leitura). `samplerLodBias=0.00`/`useEarlyDiscard=False`:
  default igual; só o override manual não-finito deixou de vazar `nan`.
- Frame generation: continua ausente. Nenhum link/nome de fonte do jogo
  adicionado.

## Arquivos alterados (26)
Código: `runtime/src/k32_sync.c`, `runtime/src/ucrt.c`,
`runtime/src/ue5_compat.c`, `runtime/src/win_extra.c`,
`runtime/src/k32_file.c`, `runtime/src/vorbis.c`, `runtime/src/hp_scan.c`,
`runtime/src/native_call.c`, `runtime/src/hp_boundary.h`,
`runtime/src/hp_superlog.h`, `gfx/hp_d3d11.cpp`,
`android/native/android_main.c`,
`android/app/src/main/java/ch/plum/re7recomp/GameImporter.java`,
`ModManager.java`, `AppUpdater.java`, `Launcher.java`,
`android/app/build.gradle.kts`, strings nos 5 locales.
Testes: `tools/test_audit_10107.c` (novo), `tools/test_event_fast.c`,
`tools/test_boundary.c`, `tools/TestModManager.java`.
Diff completo legível em `DIFF_10107.patch` (exclui vendored `gfx/dxvk_*`,
`jit/target`, binários, este relatório e o próprio patch).

## Testes rodados (host, ASan/UBSan onde aplicável)
- **Novo** `tools/test_audit_10107.c` (`W64_LOWMEM=1`): PASS — B1/B2
  (falha de `pthread_create` forçada), B3, B4, B6, B8 (arena).
- Nomeados: `test_boundary` PASS (inclui casos novos H1/M1),
  `test_superlog` PASS, `test_cheat_scan` PASS, `test_cheats_mods` PASS,
  `test_lock_core` PASS, `test_event_fast` PASS (semântica B4 nova).
- Demais harnesses C de `tools/`: todos PASS (`test_audio_prio`,
  `test_cutscene_capture`, `test_drs_shadow`, `test_guest_sample`,
  `test_hotpath`, `test_io_cache`, `test_present_count`, `test_sched`,
  `test_wave2/3/4/6/7/8/9/10/12/13`, `TestFpsMeter`). Os 4 que pedem `.c`
  extras foram compilados conforme o cabeçalho de cada um.
- `cargo test --lib` em `jit/`: **49 passed, 0 failed** (JIT não mudou).
- `gcc -fsyntax-only -Wall -Wextra` em `runtime/src/*.c`: 32/33 OK;
  `vorbis.c` falha só pelo `third_party/stb` ausente (pré-existente,
  symlink para fora da árvore) — com um stub mínimo do stb em /tmp, a
  sintaxe do arquivo alterado passa. Warnings restantes são os
  pré-existentes já registrados na auditoria.
- Helper do H6 extraído e testado isolado: PASS (casos acima).
- Strings: XML dos 5 locales válido; 4 chaves novas presentes nos 5.
- **Não compilou no host** (pré-existente, prova é o CI): Java/Android
  (sem `javac`/SDK neste host — `TestModManager` e o código Java novo são
  revisão de código), `gfx/hp_d3d11.cpp` (headers DXVK ausentes),
  `android/native/android_main.c` (headers SDL/Android ausentes; o helper
  novo foi testado isolado).

## Não aplicado / limites honestos
- H3, H4, H7: registros, sem correção (motivos acima).
- M2, M4: gated em medição/sessão já planejada; nada ligado.
- B9 sem regressão de host; Java sem compilação local; H2/H1 em
  `hp_d3d11.cpp` sem compilação local. O CI verde é a prova de build, e o
  teste no celular continua sendo o já pendente (sessão limpa da 10106) —
  nenhum item daqui pede teste novo no celular além dele, mas a 10107 em
  si só sobe com o "sobe" do Eai depois da revisão.

## Revisão

Revisor independente, 2026-12-27. Método: li a auditoria inteira
(incluindo a revisão independente e as 4 correções reprovadas como
escritas), regenerei o diff entre `re7-tso-10102` e esta árvore
(idêntico byte a byte ao `DIFF_10107.patch`, 26 arquivos, mesma lista
do relatório — nada aplicado fora do relatório, nada relatado sem
estar no código) e conferi cada item no código real. Rodei eu mesmo:
`test_audit_10107` (W64_LOWMEM=1), `test_boundary`, `test_event_fast`,
`test_lock_core`, `test_cheat_scan` (ALL OK rodando da raiz da árvore;
de /tmp ele aborta por headroom de disco do ambiente, não é
regressão) e `test_superlog`, todos compilados com ASan/UBSan e
PASS; `cargo test --lib` em `jit/`: 49 passed; sintaxe
`gcc -fsyntax-only -Wall -Wextra` em `runtime/src/*.c`: 32/33, só
`vorbis.c` pelo `third_party/stb` ausente (pré-existente); XML dos 5
locales válido, 607 chaves idênticas nos 5, 4 chaves novas com
formatadores coerentes; helper do H6 extraído e testado (unset/nan/
inf/−inf/junk → 0.0, 0.5 → 0.5, 5 → 1.0, −5 → −2.0). Sem `javac` no
host (confirmado) e sem headers DXVK/SDL: Java, `hp_d3d11.cpp` e
`android_main.c` continuam revisão de código, prova é o CI.

### Veredito por item

- **B1 — APROVADO.** `spawn_detached_thread` sempre detached, attr
  sempre destruído, retorno sempre checado/logado. Em falha no
  `SubmitThreadpoolWork_`, `pending--` + broadcast sob o mutex: o wait
  nunca espera thread inexistente; callback descartado e logado é
  estritamente melhor que congelar. Sites irmãos
  (RegisterWait/CreateTimerQueueTimer) retornam 0, `*out = 0`,
  last-error, objeto liberado — sem `pthread_detach` em `th` não
  inicializado. Dispatcher de waitable timers idem, com retry na
  próxima chamada (ressalva menor: o retry re-inicializa o
  `pthread_cond_t` sem waiters — inofensivo na prática). Objetos
  vazados de propósito (`CloseThreadpoolWork_` no-op) continuam
  seguros contra use-after-free. Harness força a falha e prova.
- **B2 — APROVADO.** `calloc` checado, spawn detached (join no close
  poderia travar vindo do próprio callback — ressalva do revisor
  seguida), fechamento cooperativo intacto, `t` vazado de propósito
  continua seguro (thread detached sai sozinha, ninguém dereferencia
  depois). `CreateThreadpoolWork_` e `CreateThread_` com a mesma
  checagem; `free(t)` em falha de criação é seguro (thread nunca
  nasceu).
- **B3 — APROVADO.** Guardas de overflow em heap/scalable/aligned,
  **sem** teto de alinhamento (correção reprovada não aplicada);
  alinhamento gigante potência de dois simplesmente falha no
  `malloc`. Realloc gigante mantém o bloco antigo. Harness prova
  `SIZE_MAX-8`/`SIZE_MAX` → NULL com bloco intacto.
- **B4 — APROVADO.** Guest: soma em 64 bits, `prev + add > max` falha
  sem tocar contagem nem prev-out, `ERROR_TOO_MANY_POSTS`;
  `SignalObjectAndWait_` idem com `WAIT_FAILED`. Interno +1
  (`w64_sem_release`, rollback do WaitForMultipleObjects) mantém o
  clamp — caminho DXVK intacto. Criação guest validada; criação
  interna nunca falha (max ≤ 0 → `INT32_MAX`, inicial clampado),
  preservando a semântica antiga do host. Teste antigo do clamp
  atualizado para a semântica Windows, não apagado.
- **B5 — APROVADO.** Dois tetos durante a cópia, antes de cada
  escrita: declarado quando conhecido (ZIP sempre; SAF só se
  provedor informa > 0 — ressalva do revisor seguida) e piso duro de
  espaço livre sempre. Zip64 negativo rejeitado, somas saturantes,
  stream curto aborta, `.part` apagado nas falhas de cópia (única
  exceção: falha de rename no fim ainda deixa o `.part`, como antes —
  o "toda falha" do relatório é levemente otimista, sem risco).
  Reserva de 500 MiB pode recusar importação legítima em celular com
  menos que isso livre, mas é a mesma reserva que a pré-checagem já
  impunha antes desta correção — política existente, não regressão.
- **B6 — APROVADO.** `me != 0` nos dois caminhos recursivos; com tid
  0 a thread disputa o `state` CAS de verdade (o lock é por `state`,
  não por `owner`), segundo tryenter tid 0 falha — harness prova.
  Reentrar recursivamente com tid 0 travaria, mas isso é a exclusão
  mútua funcionando; o comportamento antigo era entrar sem travar.
- **B7 — APROVADO.** Tabela reusada entre retries, `g_nregions`
  zerado antes de reencher e no overflow, sem `free`+`malloc`.
  Arquivo de candidatos truncado (ou `fstat` falhando) aborta antes
  do rename, mantendo o anterior. Scanner continua somente leitura.
- **B8 — APROVADO.** Todos os sites com capacidade só após sucesso:
  arena (run perdida e logada em falha, lista antiga válida; malloc
  inicial checado com fallback para heap normal), views (munmap +
  falha limpa), registry ×4 via helper único com cada chamador
  falhando sem escrever fora da capacidade, vorbis (buffer/cap
  antigos mantidos, calloc do wrapper checado) e INI (reserva antes
  de escrever, `snprintf` nunca trunca, OOM não toca o arquivo em
  disco, cleanup único sem double-free — `line_copy`/`buf` anulados
  após free). Harness força o realloc da arena.
- **B9 — APROVADO.** `oom_abort` log+abort nos 4 alocadores,
  destravando o mutex de init antes onde havia; sem `w64_fatal`
  (exige `CPU*` inexistente ali). Nenhum chamador poderia se
  recuperar; abort com causa no log é melhor que SIGSEGV mudo.
- **H1 — APROVADO, com resíduo nomeado.** Slot no byte alto da chave
  (escalar e array), hit legítimo intacto (mesmo método = mesmo slot
  = mesma chave; harness prova slot diferente = miss), bucket do
  superlog ignora o byte alto nos bases dedup, slot > 255 degrada
  para forwarding. Fold detectado (`matches > 1`) nunca pula: mesmo
  base vira REG4/REG8, cross-base reg4 vira STATE_RESET (invalida
  tudo do contexto), não-skip de mesmo base mantém o kind. Resíduo:
  cross-base com forma reg8 vira `NK_GENERIC` — o método em si nunca
  pula e a chamada é encaminhada exata, mas nenhuma invalidação de
  entradas velhas é representável nesse kind, então uma entrada
  stale de outra classe poderia, em tese, acertar depois. Isso exige
  ICF real dobrando dois métodos (sem evidência no build, sem
  `--icf`) e o comportamento anterior era estritamente pior; o
  comentário no código é honesto sobre o limite. Não bloqueia.
- **H2 — APROVADO.** QI primeiro em todos os probes, identidade
  conferida, Release sempre pareado (falha de QI não vaza, sucesso
  com ponteiro diferente libera e rejeita). A classificação é
  idêntica à antiga em todos os casos (candidato ou não, o resultado
  é o mesmo; só muda a ordem e some a leitura fora da vtable). Custo
  é uma vez por endereço de método, fora do caminho quente. A sonda
  0–2 sem QI (reprovada) não foi usada.
- **H5 — APROVADO.** `NO_APK_FOR_VARIANT` só quando existe APK da
  outra variante e nenhum da própria; sem APK nenhum o erro antigo
  continua. Nenhuma lógica de seleção/download/instalação mudou.
  Mensagem nos 5 locales, switch do Launcher cobre o caso novo.
- **H6 — REPROVADO como escrito (bloqueador abaixo).** O mecanismo
  está certo: helper único substitui as 8 cópias (conferi as 8),
  default travado 0.00 intacto, clamp igual, não-finito cai para
  0.00, override por propriedade continua por desenho. O problema é
  só de compilação não verificável neste host.
- **M1 — APROVADO.** Default realmente OFF: ninguém exporta
  `HP_COM_DEDUP_TRYLOCK` (grep em Java/native/runtime — só o leitor),
  gate exato `=1` via `hp_sched_env_on`, `_Atomic` com CAS (padrão
  H7 não copiado). Poison sempre bloqueia, nunca descartado. Record
  normal descartado sobe o epoch global, então a entrada velha que
  ele substituiria nunca mais acerta — inclusive o caso que o
  revisor da auditoria apontou. Epoch global invalida entradas de
  outros contextos junto: custo só de desempenho, nunca de
  correção, e só no opt-in. Record do array continua bloqueante.
  Contador de descartados logado para a medição por ms; nenhum ganho
  afirmado. O trylock puro reprovado não foi aplicado.
- **M3 — APROVADO.** `spin_budget_get` lê cada gate uma vez; os
  valores são imutáveis após o primeiro parse, budget idêntico em
  todos os ramos — neutro por construção, sem alegação de ganho.
- **M5 — APROVADO.** Teto = espaço utilizável − reserva de 500 MiB,
  checado antes de cada escrita, temporário apagado no abort
  (rollback existente), **sem** teto fixo (correção reprovada não
  aplicada): mod legítimo maior que qualquer patch oficial é aceito
  se couber. Celular com menos de 500 MiB livres recusa até mod
  pequeno, com mensagem localizada — mesma política de reserva do
  importador, tradeoff aceito e explícito. Recusa antecipada no
  Launcher quando o provedor informa o tamanho; cap durante a cópia
  cobre tamanho desconhecido/mentiroso. Overload de teste com cap
  explícito e regressão no `TestModManager` (não executável sem
  javac; lógica conferida por leitura, reflexão casa com a
  assinatura).
- **H3/H4/H7, M2/M4 — APROVADO não aplicar.** Registros e gates
  respeitados, motivos corretos; nada ligado por padrão.

### Hard rules — intactas (conferido no diff, não no relato)

ResizeBuffers/resolução/swapchain/`re7.exe` intocados (único diff em
`hp_d3d11.cpp` é classify/probe); as 5 flags OFF não aparecem no
diff; `samplerLodBias=0.00` default igual nas 8 emissões e
`useEarlyDiscard` não tocado; nenhum arquivo do JIT mudou (cache
`re2jit-v8` intacto, cargo 49/49); TSO opt-in OFF intocado; opt-ins
da 10106 intocados e o novo do M1 segue a mesma convenção exata;
cheats `writes=off` intocado; frame generation continua ausente;
nenhum link/nome de fonte do jogo. Versão `1.0.35-aot.1`/code 10107
consistente em `build.gradle.kts:71-72`, único lugar da árvore,
10100–10106 não reutilizados. Qualidade: estilo consistente com o
projeto, comentários honestos (inclusive onde o limite é nomeado),
sem código morto novo, strings coerentes nos 5 locales.

### Bloqueador (único)

1. **`android/native/android_main.c:213` — `isfinite` sem
   `<math.h>` explícito.** O arquivo não inclui `<math.h>` nem
   direta nem via headers próprios (`w64.h`, `hp_wave*.h`,
   `hp_scan.h` etc. não o incluem; quem inclui é `hp_boundary.h`,
   que o `android_main.c` não inclui). A declaração de `isfinite`
   depende hoje de include transitivo do `<SDL3/SDL.h>`, que não dá
   para verificar neste host (sem headers SDL, o arquivo não compila
   aqui — como o próprio relatório registra). Se o SDL da CI não
   trouxer `<math.h>`, é erro de compilação (declaração implícita) e
   um ciclo de CI vermelho à toa. Correção exigida: adicionar
   `#include <math.h>` aos includes do topo de
   `android/native/android_main.c`. Uma linha, zero risco, elimina a
   dependência de include transitivo. Nenhuma outra mudança pedida;
   versão 10107 pode ficar (nada subiu ainda).

### Veredito final

**FAIL para subida como está** — por um único bloqueador trivial de
uma linha (item 1 acima). Todos os itens B1–B9/H1/H2/H5/M1/M3/M5
estão aprovados no mecanismo, sem regressão, deadlock, use-after-free
ou mudança de semântica guest indevida encontrados; H6 está aprovado
no mecanismo e reprovado só pelo include. Com o `#include <math.h>`
adicionado (e o diff regenerado), meu veredito vira PASS sem nova
revisão completa — basta conferir essa linha. A subida continua
dependendo do "sobe" explícito do Eai e do CI verde como prova de
build do Java/`hp_d3d11.cpp`/`android_main.c`.

### Correção do bloqueador (2026-12-27, após a revisão)

O veredito acima fica como registro; a correção pedida foi aplicada:
`#include <math.h>` adicionado na linha 23 de
`android/native/android_main.c`, entre `#include <malloc.h>` e
`#include <pthread.h>` (ordem alfabética dos includes do topo). O
`isfinite` do helper do H6 passa a estar na linha 214, agora com a
declaração explícita, sem depender de include transitivo do SDL.
`DIFF_10107.patch` regenerado contra `re7-tso-10102` com o mesmo
comando/exclusões de antes (`gfx/dxvk_*`, `target`, binários, este
relatório e o próprio patch fora; 26 arquivos). Conferência do patch
novo contra o anterior: a única mudança de conteúdo é o hunk novo com
`+#include <math.h>`; o resto é o timestamp do `android_main.c` e o
deslocamento de +1 nos offsets dos hunks seguintes desse arquivo.
Nenhum outro arquivo mudou. Nada foi subido; a subida continua
dependendo do "sobe" explícito do Eai e do CI verde.
