# Sampler v2 — separar "libc esperando" de "libc trabalhando"

Build de teste preparada **localmente**: `1.0.28-aot.1` / versionCode `10100`
(base `1.0.27-aot.1` / `10099`). **Nada subiu**: sem upload, sem push, sem
commit em lugar nenhum. A decisão de subir continua sendo do dono ("sobe").

## Por quê

Na sessão conhecida o sampler v1 mostrou `host_libc=65,6%`, `guest=26,3%`,
`main_samples=0`. O v1 classificava um PC host só pela faixa de módulo
(`/proc/self/maps`), então os 65,6% misturavam duas coisas opostas:
thread **parada esperando** (futex/`pthread_cond_wait`) e thread
**trabalhando** (`memcpy`, `malloc`). A hipótese a validar é que boa parte
desse bloco é espera, não trabalho. O v2 mede isso em vez de chutar.

## O que mudou (arquivos)

- `runtime/src/hp_guest_sample.h` — lógica pura nova, testável no host:
  enum de categorias v2 (`wait`, `libc_work`, `libc_lock`, `libc_other`,
  além de `guest`/`dxvk`/`driver`/`runtime`/`other`/`no_index`),
  `hp_gs_classify_symbol()` (nome de símbolo → categoria),
  `hp_gs_classify_path()` (movida do `.c`, regras idênticas),
  `hp_gs_parse_stat_cpu()` (utime/stime de `/proc/.../stat`) e a
  validade por série de CPU (`hp_gs_cpu_snapshot_t` +
  `hp_gs_cpu_{proc,main,guest}_cores()`, correção pós-revisão).
  Buckets v1 intactos, sem renumerar.
- `runtime/src/hp_guest_sample.c` — handler conta o PC bruto em tabelas
  atômicas fixas novas (libc separada de runtime/other, 4096 slots cada);
  no dump, a thread do sampler resolve símbolos com `dladdr`, classifica,
  imprime a linha `v2` + até 12 linhas `hosttopNN`, e lê CPU por janela
  via `/proc/self/task/<tid>/stat` + `/proc/self/stat`.
- `runtime/src/core.c` — hook novo `w64_guest_sample_tids()` copia os host
  tids registrados (mesmo conjunto que `signal_all` sinaliza), sob o mesmo
  mutex do registro. Só a thread do sampler chama.
- `tools/test_guest_sample.c` — testes novos de classificação (símbolo →
  categoria, caminho → módulo), de parse de stat e de validade por
  série/churn de CPU (`test_cpu_cores`).
- `android/app/build.gradle.kts` — único bump: `1.0.27-aot.1`→`1.0.28-aot.1`,
  `10099`→`10100`.

Nada mais foi tocado: aba Cheats & Mods, scanner somente-leitura,
diagnóstico com `hp_hotfirst.txt` e catálogo mestre v1/239
(`android/app/src/main/assets/hp_hotfirst_master.txt`) confirmados
presentes e intactos. Flags `W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`,
`HP_NEON_COPY`, `HP_DIRCACHE`, `HP_IO_CACHE` continuam OFF (o
`setenv(...,"0",0)` explícito em `android_main.c` não foi mexido).
ResizeBuffers/resolução/swapchain/`re7.exe` intocados,
`samplerLodBias=0.00` e `useEarlyDiscard=False` intocados, VRAM 1800,
cache `re2jit-v8`, default DXVK 3.2.1 + FristOneRR — tudo como estava.
Opt-in e kill-switches idênticos: só liga com `HP_GUEST_SAMPLE=1` exato,
`HP_GUEST_SAMPLE=0` desliga, período `HP_GUEST_SAMPLE_MS=1..16`.

## Mecanismo

1. **Handler (async-signal-safe, como no v1):** nenhuma alocação, lock ou
   IO. Além do bucket v1, ele só conta o PC bruto numa tabela atômica
   limitada (mesmo `hp_gs_count` com teto de probes do v1): tabela própria
   para amostras libc, outra para runtime/other. PCs de DXVK/driver não
   são gravados — a categoria deles já é exata pelo bucket de faixa, e a
   cardinalidade alta deles não pode expulsar os PCs de futex/memcpy que
   a separação precisa. Drops são contados (`host_pc_dropped`).
2. **Dump (thread do sampler, fora do handler):** `dladdr` em cada PC
   distinto gravado, classificação por nome:
   - `wait`: wrappers bloqueantes conhecidos — futex (exceto wake),
     `pthread_cond_*wait*`, `ppoll`/`poll`/`epoll_wait`, `nanosleep`/
     `clock_nanosleep`, `sigsuspend`, semáforo, e IO bloqueante
     identificável (`read`/`write`/`recv`/`send` e variantes — o wrapper
     é um stub de syscall, amostra de parede dentro dele é a thread
     parada no kernel). Nomes internos do bionic com `_` inicial são
     normalizados (`__futex_wait_ex`, `__pthread_cond_timedwait`,
     `__memcpy_aarch64_simd`).
   - `libc_lock`: aquisição de mutex/rwlock/spin (`pthread_mutex_lock`,
     `pthread_rwlock_rdlock`, `__cxa_guard_acquire`, mutex do libc++).
     Categoria própria: espera por lock não é escondida nem em `wait`
     nem em `work`. `unlock` não conta; `clock_gettime` não conta
     (contém "lock" como substring — armadilha coberta em teste).
     `trylock`/`tryrdlock`/`trywrlock` também não contam (não
     bloqueiam — tentativa rápida, vão para `libc_other`).
   - `libc_work`: `memcpy`/`memmove`/`memset`/`malloc`/`free`/`realloc`/
     `calloc`, string functions, `operator new/delete` do libc++.
   - `libc_other`: símbolo resolvido mas fora das listas.
   - `libc_unresolved`: parte do bucket libc que a tabela de PCs não
     capturou (drop) ou sem símbolo — reportada, nunca sumida.
   Só amostras do módulo libc são refinadas por nome; um símbolo com cara
   de `memcpy` dentro do DXVK continua sendo tempo DXVK, e espera interna
   de driver continua `driver` (só wrappers libc conhecidos ganham `wait`).
3. **CPU real por janela:** uma vez por janela a thread do sampler lê
   utime+stime de cada tid guest registrado e do processo inteiro.
   Delta / `CLK_TCK` / segundos da janela = núcleos ocupados em média
   (`cpu_guest_cores`, `cpu_proc_cores`, `cpu_main_cores`). O total do
   processo inclui threads host que o sampler nunca sinaliza (render do
   DXVK, SDL, o próprio sampler) — é a única visão dessa thread aqui.
   Não é ponderação por amostra; é um medidor independente ao lado.
   **Validade é por série** (correção pós-revisão, ver abaixo): processo,
   main e cada tid guest têm flag própria de leitura; série inválida em
   qualquer ponta da janela imprime `-1.00` só nela — nunca `0.00` falso
   (main fora do conjunto / stat ilegível) e nunca delta contra um zero
   não lido (ticks da vida inteira da thread contados numa janela só).
   O delta guest soma **só tids presentes e lidos com sucesso nos dois
   snapshots** (interseção): tid que entra, sai ou falha leitura fica
   fora dos dois lados. Sob churn, `cpu_guest_cores` é o subconjunto
   comum — limite inferior, não o total exato; `cpu_proc_cores` continua
   exato para o processo. Sem nenhum tid comum, guest é `-1.00` (exceto
   zero guest nos dois snapshots, aí `0.00` é verdade).

## Como ler o log novo

A linha v1 `[guest-sample] ... host_libc=...` continua **idêntica**
(compatibilidade com parsers existentes). Logo depois vêm:

```
[guest-sample] v2 cat_guest=.. cat_dxvk=.. cat_driver=.. cat_runtime=..
  cat_wait=.. cat_libc_work=.. cat_libc_lock=.. cat_libc_other=..
  cat_libc_unresolved=.. cat_other=.. cat_no_index=.. |
  main_wait=.. main_libc_work=.. main_libc_lock=.. main_libc_other=..
  main_libc_unresolved=.. |
  cpu_guest_cores=.. cpu_proc_cores=.. cpu_main_cores=..
  guest_tids=.. cpu_missing=.. host_pc_dropped=..
[guest-sample] hosttop01 cat=wait n=.. pct=.. main_n=.. sym=.. mod=..
... até hosttop12, depois as linhas topNN de função guest do v1
```

Percentuais `cat_*` são das amostras da janela; `main_*` são das amostras
da thread principal (se `main_samples=0` de novo, vêm zerados — esse
problema conhecido não é resolvido aqui). `cpu_*_cores=-1.00` significa
delta inutilizável **naquela série** (leitura falhou numa das pontas,
main fora do conjunto, ticks andaram para trás/reuso de tid, ou nenhum
tid guest comum aos dois snapshots), não zero — as outras séries da
mesma linha continuam válidas. As linhas `hosttop` mostram os **nomes reais** dos
símbolos: se o `dladdr` no celular resolver nomes estranhos, dá para ver
na hora em vez de confiar cegamente nas categorias.

## O que prova ou derruba a hipótese "libc é espera"

- **Prova (espera domina):** `cat_wait` perto dos antigos ~65% com
  `cat_libc_work` pequeno, `hosttop` encabeçado por
  `pthread_cond_wait`/`__futex_wait*`, **e** `cpu_guest_cores` bem abaixo
  do número de threads amostradas (parede alta, CPU baixa = parado).
- **Derruba (é trabalho):** `cat_libc_work` grande com `hosttop` em
  `memcpy`/`malloc`/`memset` e `cpu_guest_cores` alto acompanhando.
- **Meio-termo importante:** `cat_libc_lock` grande = contenção de lock,
  que é espera mas com causa diferente (quem segura o lock importa).
- **Não conclui nada:** `cat_libc_unresolved` ou `cat_libc_other` grandes,
  ou `hosttop` com `sym=?` — aí o `dladdr` não resolveu os símbolos
  internos da libc naquele aparelho e a separação não é confiável
  naquela sessão. Isso aparece no log em vez de virar chute.

## Limites honestos

- **0 FPS direto.** Isto é instrumento de medição; não acelera nada e
  nenhum ganho é prometido. Benefício em celular: **não provado** — Java/
  Android só prova na CI e o comportamento do `dladdr` sobre símbolos
  internos do bionic só se confirma no log do aparelho.
- Amostragem continua por tempo de parede a ~1 ms sobre threads guest
  não-idle; thread principal e thread de render do DXVK seguem com as
  limitações conhecidas (`main_samples=0` na sessão conhecida; render só
  aparece no `cpu_proc_cores` agregado, sem atribuição).
- `dladdr` devolve o símbolo dinâmico mais próximo: PC num helper
  estático interno da libc pode cair no nome exportado vizinho e ser
  classificado errado. As linhas `hosttop` existem para auditar isso.
- `cpu_guest_cores` é a interseção de tids válidos nos dois snapshots:
  sob churn (thread entra/sai/falha leitura no meio da janela) ele
  subconta — é limite inferior do subconjunto comum, nunca inclui ticks
  de vida inteira de quem entrou. `cpu_missing` mostra quantos tids
  falharam leitura no snapshot atual. `cpu_proc_cores` não tem esse
  problema, mas mistura guest + host.
- **IO conta como `wait` por desenho** (achado baixo, não corrigido):
  `read`/`write`/`recv`/`send` e variantes são classificados como espera
  porque o wrapper é um stub de syscall e amostra de parede dentro dele
  normalmente é thread parada no kernel. IO não-bloqueante ou cópia
  rápida dentro do wrapper seria contada como espera mesmo assim; as
  linhas `hosttop` mostram o nome para auditar.
- **Merge do `hosttop`** (achado baixo, não corrigido): entradas com o
  mesmo símbolo+módulo são somadas numa linha só e o `cat=` exibido é o
  da primeira entrada fundida. Os totais `cat_*` são calculados antes do
  merge e não são afetados; só o rótulo de categoria de uma linha
  `hosttop` fundida pode não representar todas as amostras somadas nela.
- **Race residual do v1** (achado baixo, não corrigido): sinal entregue
  depois da graça de 3 ms na virada de janela cai na janela seguinte ou
  se perde da anterior (visível como `sent != samples`), e os buffers
  duplos de snapshot/faixas são reescritos assumindo que nenhum handler
  antigo ainda os lê. É limitado e visível, mas não é zero.
- Overhead novo: contagem atômica extra no handler só para amostras
  host, `dladdr` por PC distinto uma vez por janela, e leitura de
  `/proc` por janela — tudo atrás do mesmo opt-in `HP_GUEST_SAMPLE=1`.
  Como no v1, vale A/B ligado/desligado antes de confiar nos números.

## Testes rodados (host)

```
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined \
   -Iruntime/src tools/test_guest_sample.c -o /tmp/test_guest_sample -lpthread
/tmp/test_guest_sample
→ pdata ok / snapshot ok / ranges ok / count ok / verdict ok /
  unblock ok / classify ok / parse_stat ok / cpu_cores ok /
  test_guest_sample PASS
```

O teste novo pegou um bug real durante a implementação
(`pthread_mutex_unlock` caía em `libc_lock` pelo padrão mutex+lock);
corrigido e coberto. Syntax-check host de `hp_guest_sample.c` e `core.c`
(`cc -fsyntax-only -Iruntime/src -Iruntime/include`) passou; o único
warning é pré-existente em `runtime/include/cpu64.h`, fora do escopo.
Isso **não** prova build Android — só a CI prova.

## Correção pós-revisão (validade por série + trylock)

Revisão apontou um achado médio: só o stat do processo tinha validade
(`cpu_valid`); `guest_ticks`/`main_ticks` não. Main fora do conjunto ou
ilegível nas duas janelas imprimia `cpu_main_cores=0.00` falso, e leitura
falha na janela anterior + ok na atual fazia o delta contar os ticks da
vida inteira da thread (cores absurdamente altos) — idem para tid guest
que entrava no conjunto no meio da janela. Correção, sem novo bump
(segue `1.0.28-aot.1`/`10100`), sem upload/push/commit:

- `runtime/src/hp_guest_sample.h` — `hp_gs_cpu_snapshot_t` com validade
  própria por série (processo, main, cada tid) e funções puras
  `hp_gs_cpu_{proc,main,guest}_cores()`: série inválida em qualquer
  ponta, main desconhecida/trocada, ticks para trás ou tid duplicado →
  `-1.0` só naquela série. Guest = interseção de tids presentes e lidos
  nos dois snapshots (desenho documentado no header e acima); quem
  entra/sai/falha fica fora dos dois lados. Também: `trylock`/
  `tryrdlock`/`trywrlock`/`try_lock` → `libc_other` em
  `hp_gs_classify_symbol()` (trylock não bloqueia; achado baixo).
- `runtime/src/hp_guest_sample.c` — snapshot preenche ticks+validade por
  tid, `main_valid` só quando a main está no conjunto e o stat leu; o
  dump chama as funções por série (sem `cpu_valid` global).
- `tools/test_guest_sample.c` — `test_cpu_cores` cobre: inválido em cada
  ponta por série, main ausente com ticks enormes do outro lado, churn
  (entra com ticks de vida inteira / sai / falha leitura), nenhum tid
  comum, zero guest nos dois lados, ticks para trás, tid duplicado;
  classificação cobre os três trylocks citados + `trywrlock`.
- Achados baixos restantes **não** corrigidos agora, registrados como
  limites conhecidos acima: IO como `wait` por desenho, merge do
  `hosttop`, race residual do v1.

## Auditoria

`python3 tools/audit_clean_tree.py` foi rodado; resultado registrado na
entrega desta tarefa. A árvore não é repositório git local, então o
script (que lista arquivos via `git ls-files`) não tem como passar aqui
do mesmo jeito que no repo — nenhum arquivo foi apagado por causa disso,
incluindo os relatórios `.md` pré-existentes na raiz e este.
