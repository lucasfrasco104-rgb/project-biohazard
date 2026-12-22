# Scanner de memória (somente leitura) — relatório do programador

Base: a mesma árvore `~/workspace/re7-cheats-mods` da aba Cheats &
Mods (cópia isolada da 1.0.27-aot.1/code 10099), sem `.git`.
**Nada subiu**: sem commit, push, dispatch ou bump de versão
(`versionName 1.0.27-aot.1` / `versionCode 10099` intactos).
Regras duras conferidas no diff contra `~/workspace/re7-amigo-1027`:
nenhuma linha nova/alterada toca ResizeBuffers, resolução,
swapchain, `re7.exe`, os 5 flags de tela preta
(`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), `samplerLodBias=0.00`,
`useEarlyDiscard=False` ou os defaults DXVK 3.2.1 + FristOneRR.

## Estado honesto (leia primeiro)

**Vida/bala infinita NÃO funcionam ainda.** Os cheats continuam
`profile=unverified writes=off`, sem nenhuma escrita em memória
guest. O que existe agora é o instrumento para descobrir os
endereços de verdade numa sessão do dono: um scanner somente
leitura que encontra valores que caem quando ele toma dano/gasta
bala e sobem quando ele cura/recarrega. Só depois de confirmar os
candidatos numa segunda sessão é que um perfil verificado pode ser
preenchido em `hp_cheat_profiles[]` e o efeito ligado.

## Como o scanner funciona

- **Liga na aba Cheats & Mods**: toggle novo "Scanner de memória
  (só leitura)", default OFF, persistido (`cheat_scan`), vale na
  próxima abertura (extra → `HP_CHEAT_SCAN`). "Desligar todos os
  cheats" também desliga o scanner. Kill-switch `HP_CHEATS=0`
  vence tudo. Desligado = custo zero (sem thread, sem arquivo,
  sem log; a linha do Menu rápido nem aparece).
- **Marca no Menu rápido que já existe** (PadView, aba Capturas):
  botão novo "🔎 Scanner: marcar N" que só aparece com o scanner
  ligado, com legenda do passo atual e quantos candidatos restam.
  Evidência de código: o Menu rápido já é um overlay desenhado
  pelo PadView sem tocar na superfície SDL
  (`PadView.java`, comentário "Quick Menu (Steam Deck style)"),
  já tem ações JNI a partir de linhas (`qActivate`, ex.:
  `nativeSyncCaches`, exportar log na mesma aba Capturas) e já
  redesenha por ticker com o drawer aberto — o estado do scanner
  (pronto/escaneando/pronto/erro + candidatos) é lido via JNI
  nesse redesenho. Nenhuma UI nova foi inventada.
- **Marcas** (até 6, alternando): 1 = foto inicial (coleta todo
  valor plausível de vida/bala); 2 = depois de dano/gastar bala
  (só sobrevivem valores que **caíram**); 3 = depois de
  curar/recarregar (só os que **subiram**); 4–6 repetem
  caiu/subiu se a lista ainda estiver grande. Cada marca roda
  numa thread própria de baixa prioridade (núcleos pequenos),
  fora da thread de render, e loga contagens + duração
  (`[scan] markN ...`). Quando restam ≤512 candidatos (da marca 3
  em diante) eles são logados um a um (`[scan-cand] va=...
  module+0x.../arena+0x.../anon+0x... kind=f32/i32 init/prev/cur`).
- **Somente leitura por construção**: a única leitura de memória
  guest é `pread(/proc/self/mem)`; não há dereferência direta de
  ponteiro guest (região liberada no meio do scan vira leitura
  curta, não crash) e não existe caminho de escrita. Nenhum
  offset foi inventado.
- **Regiões escaneadas** (sem chute de layout): entradas de
  `/proc/self/maps` `rw` não-executáveis anônimas/`[heap]`/arena
  memfd `w64heap` — isso cobre a imagem do módulo (mapeada RW
  anônima em `modules.c`), o heap grande/VirtualAlloc do guest
  (arena, `k32_sync.c`) e alocações anônimas. Fora: arquivos
  (.so/APK), stacks, memória GPU kgsl/dmabuf, outros memfds e a
  arena de código JIT (é RX, cai na regra não-executável).
  Memória anônima do host (heap Java, alocações host do DXVK) não
  se distingue da do guest em `maps` e entra junto: só gera
  candidato-ruído que o filtro caiu/subiu elimina.
- **Só páginas residentes** (`mincore`): a arena de 48 GiB e as
  reservas NORESERVE são quase só buracos não tocados; ler tudo
  faultaria páginas à toa num celular já com ~3,3 GB de RSS +
  swap. Página em swap é pulada (o objeto do jogador, quente
  durante o jogo, está residente). A identidade do módulo
  (base/tamanho/entry) é logada na armação para amarrar os RVAs
  ao binário da sessão.
- **Candidatos em disco, não em RAM**: arquivo
  `user/cheat_scan_candidates.bin`, registros de 24 B ordenados
  por endereço, streaming nos dois sentidos (janela de leitura de
  256 KiB nos filtros). RAM do scanner: buffers limitados
  (~1,5 MiB) + tabela de regiões (≤512 KiB). A memória guest
  inteira nunca é copiada. O arquivo é apagado na próxima
  abertura com scanner ligado.
- **Tetos duros** (estourou = aborta e loga o motivo, sem comer
  o celular): 12 milhões de candidatos (~288 MiB de arquivo),
  16384 regiões, 2,5 GiB residentes escaneados, 180 s por marca,
  640 MiB livres exigidos na pasta de dados antes da marca 1
  (candidatos ~288 MiB + `.tmp` do filtro ~288 MiB).
- **Janelas de plausibilidade** (heurística do scanner, não fato
  do jogo; estão no log se der zero sobreviventes): float de vida
  5..3000, int de bala 1..300 na marca 1; nas seguintes o valor
  pode chegar a 0 mas não passar do teto. Float precisa mover de
  verdade (épsilon relativo), int precisa mover ≥1 (uma bala
  conta). Vida em escala 0..1 ou reserva de bala >300 seriam
  perdidas — limitação assumida e documentada no código.

## Diagnóstico com hp_hotfirst.txt: ENTROU

A correção preparada em `~/workspace/proactivity/re7-diag-hotfirst/tree`
foi portada limpa: o diff contra a base provável
`~/workspace/re7-amigo-1027` toca só `DiagnosticPackage.java` e
`tools/TestDiagnosticPackage.java`, e o `DiagnosticPackage.java`
desta árvore era idêntico ao da base (sem conflito com a aba de
cheats nem com o scanner). Os dois arquivos foram copiados
idênticos aos da árvore de origem (conferido com `diff`). Ou
seja: uma decisão só — build de teste com aba + scanner +
diagnóstico trazendo `hp_hotfirst.txt` automaticamente.

## O teste único no celular (quando ele disser "sobe")

1. Na aba **Cheats & Mods**, ligar **Scanner de memória (só
   leitura)**. (Não precisa ligar nenhum cheat.)
2. Abrir o jogo, entrar num save onde dá pra tomar dano, curar e
   atirar/recarregar. Arma carregada, vida cheia se der.
3. Abrir o **Menu rápido** → aba **Capturas** → tocar
   **"🔎 Scanner: marcar 1"**. Esperar o aviso sumir / reabrir o
   menu e ver que o botão virou "marcar 2" (pode levar um tempo;
   o jogo pode engasgar durante a marca 1).
4. Fechar o menu, **tomar dano e atirar algumas balas** (sem
   curar/recarregar ainda).
5. Menu rápido → Capturas → **"marcar 2"**. Esperar virar
   "marcar 3".
6. **Curar e recarregar** (vida e bala voltam a subir).
7. Menu rápido → Capturas → **"marcar 3"**. Esperar terminar.
8. Se o botão ainda mostrar muitos candidatos, repetir o ciclo:
   dano/atirar → marcar 4; curar/recarregar → marcar 5.
9. Na mesma aba Capturas, **exportar o log** e mandar. Depois
   desligar o scanner na aba Cheats & Mods.

## O que o log precisa provar

- `[settings] cheats ... scan=1` e `[scan] armed read-only
  writes=off` + identidade do módulo (base/tamanho/entry batendo
  com o binário conhecido).
- `[scan] mark1 snapshot done candidates=... resident=...
  duration=...` sem ABORT (tetos não estourados).
- `mark2 decreased survivors=` bem menor que a marca 1, e
  `mark3 increased survivors=` menor ainda — idealmente dezenas
  ou menos, com linhas `[scan-cand]` mostrando valores que fazem
  sentido (float caindo/subindo = vida; int caindo/subindo =
  bala).
- Se der ABORT ou zero sobreviventes, o motivo está na linha
  `[scan]` e a próxima iteração ajusta teto/janela com essa
  evidência — sem chute.

## O que falta depois (não é esta build)

1. **Segunda sessão de confirmação**: repetir o ciclo (ou ler os
   endereços candidatos) e ver os mesmos RVAs/offsets de região
   se comportando igual. Endereço de heap muda entre sessões;
   o que precisa se repetir é a estrutura (ex.: ponteiro estável
   no módulo → objeto → campo), que a análise dos candidatos
   revela.
2. Preencher `hp_cheat_profiles[]` só com o que for confirmado,
   marcado `verified`, e ligar o loop de freeze atrás das
   validações que já existem (`hp_cheats_writes_allowed` etc.).
3. Teste no celular um cheat de cada vez, com backup do save.

## Arquivos novos/alterados nesta tarefa

Novos:
- `runtime/src/hp_scan.h` — lógica pura (plausibilidade, filtro
  caiu/subiu, tetos, estados), testável no host.
- `runtime/src/hp_scan.c` — runtime do scanner (maps, mincore,
  pread, arquivo de candidatos, thread, log). Entra pelo glob
  `runtime/src/*.c` do CMake e do build host.
- `tools/test_cheat_scan.c` — teste host (lógica + sessão
  completa contra memória sintética).
- `CHEATS_SCANNER_REPORT.md` (este).

Alterados:
- `runtime/src/core.c` — include + `hp_scan_init()` ao lado de
  `hp_cheats_init()` (2 linhas).
- `android/native/android_main.c` — JNI `nativeScanMark` /
  `nativeScanStatus`.
- `Re7Activity.java` — declarações native + extra/pref →
  `HP_CHEAT_SCAN`.
- `Launcher.java` — pref `cheat_scan`, toggle na aba, extra no
  launch, log `[settings] ... scan=`, "desligar todos" inclui o
  scanner.
- `PadView.java` — linha de marcação na aba Capturas do Menu
  rápido (só com scanner ligado), ação + toast.
- 5× `strings.xml` — 14 chaves novas por locale (toggle, legenda,
  botão/estados do Menu rápido), chaves e specifiers idênticos.
- `DiagnosticPackage.java` + `tools/TestDiagnosticPackage.java`
  — portados idênticos da árvore do diagnóstico (hp_hotfirst.txt).

## Testes rodados (resultados reais)

- `cc -O1 -g -fsanitize=address,undefined -Wall
  -Iruntime/include -Iruntime/src tools/test_cheat_scan.c` →
  **ALL OK**. Inclui sessão completa do `hp_scan.c` neste
  processo: plantados vida float 1000→820→1000 e bala int
  12→7→12 numa região anônima sintética + decoys estáticos;
  marca 1 achou 5552 candidatos no processo de teste, marca 2
  (caiu) → 870, marca 3 (subiu) → 5, com os plantados
  (incl. o pós-buraco do item 1 da revisão)
  sobrevivendo, decoys eliminados, valores plantados intactos
  (só leitura) e linhas `[scan-cand]` corretas. Sem sanitizers
  a mesma sessão roda em ~0,16 s (marca 1: 6 ms em 4 MiB
  residentes); com ASan a marca 1 levou ~10 s — custo do
  sanitizer, não do algoritmo.
- `tools/test_cheats_mods.c` (ASan/UBSan) → **ALL OK** (nada
  regrediu nos cheats/mods).
- `python3 tools/test_mod_numbering.py` → **ALL OK**.
- `gcc -fsyntax-only -Wall` em `hp_scan.c`, `hp_cheats.c`,
  `core.c` → OK.
- Paridade de strings dos 5 locales (chaves + specifiers) →
  **PASS**, 601 chaves/locale (587 + 14 novas). Referências
  `R.string.*` do Java conferidas contra `values` (só
  `android.R.string.ok/cancel`, pré-existentes).
- Varredura clean-tree equivalente (a cópia não tem `.git`, o
  `tools/audit_clean_tree.py` exige git): **PASS**, 361 arquivos
  (o relatório do scanner entrou na contagem).
- **Java não compilou localmente: não há JDK/Android SDK neste
  host** (`javac`/`java` ausentes, conferido). Isso inclui o
  `TestDiagnosticPackage.java` portado. A prova do Java/APK é a
  CI, depois do "sobe" dele.

## Riscos e limitações honestos

- **Densidade de candidatos no jogo real é desconhecida.** Se a
  marca 1 passar de 12 milhões de candidatos (ou 2,5 GiB
  residentes), aborta com o motivo no log e o teste rende só
  essa evidência; a iteração seguinte aperta janela/região com
  número na mão. O arquivo de candidatos pode chegar a ~288 MiB
  temporários na pasta de dados.
- **Marca 1 pode engasgar o jogo** (ler 1–2 GiB residentes +
  escrever o arquivo, mesmo em thread de baixa prioridade) e
  levar de segundos a dezenas de segundos. É uma vez por teste.
- **Página em swap na marca 1 = valor perdido.** Mitigado pelo
  objeto do jogador estar quente, mas não garantido.
- **Janelas podem perder o valor real** (vida fora de 5..3000
  float, bala fora de 1..300 int, ou vida guardada como int/
  double/criptografada). Zero sobreviventes com log é o sinal.
- **Endereço de heap não é perfil.** Candidatos em `arena`/`anon`
  mudam entre sessões; sem a segunda sessão e a cadeia de
  ponteiros, nada vira cheat. Candidatos em `module+0x...` são
  os mais valiosos (RVA estável).
- `/proc/self/mem` + `mincore` no Android do aparelho: caminho
  padrão, mas só o teste no celular prova; se falhar, o log diz
  `[scan] ABORT ... cannot open /proc/self/mem` e nada quebra
  (scanner para, jogo segue, writes continuam off).
- Com `HP_CHEATS=0` (kill-switch via propriedade de debug, que o
  Java não enxerga) a linha do Menu rápido continua aparecendo
  como "parou" em vez de sumir; tocar nela agora dá toast (nunca
  silêncio) e estado de erro permite repetir a mesma marca
  tocando de novo. Esconder a linha nesse caso exigiria expor o
  kill-switch ao Java — não feito, documentado.
- Candidato cuja página está em swap num filtro é mantido sem
  alteração e rechecado na marca seguinte (`deferred_swap=` no
  log): pode sobrar ruído na lista final, mas nunca elimina o
  valor real por swap nem faulta páginas de volta.
- Os itens 7, 8 e 10 do revisor não foram detalhados na tarefa
  de correção recebida; não afirmo que foram corrigidos. Os
  riscos conhecidos que seguem abertos são os desta seção
  (densidade/tetos, janelas, swap, endereço de heap ≠ perfil,
  `/proc/self/mem`+`mincore` só provados no aparelho).
- A linha do scanner na aba Capturas empurra as miniaturas de
  captura para baixo enquanto o scanner estiver ligado; com ele
  desligado a aba fica exatamente como era.

## Revisão do segundo agente — correções aplicadas

Aprovado com ressalvas; corrigido nesta rodada, sem redesenho:

1. **Fallback de leitura exata** (`reader_u32`): janela que falha
   por buraco não mapeado antes do candidato agora tenta
   `pread` de 4 bytes no endereço exato antes de desistir —
   mata o falso negativo sistemático pós-buraco (vale também
   para a listagem final, que usa o mesmo leitor). Caso
   sintético novo no teste: candidato logo após buraco
   PROT_NONE sobrevive às marcas 2 e 3.
2. **Disco**: marca 1 exige ≥640 MiB livres (candidatos + `.tmp`
   do filtro, ~288 MiB cada). Arquivo de candidatos órfão é
   apagado na abertura **mesmo com scanner desligado ou
   kill-switch** (dois `unlink` no boot).
3. **Filtro não faulta swap**: `mincore` por página (com cache,
   candidatos ordenados) antes de ler; não-residente = mantido
   intacto e rechecado na próxima marca, contado como
   `deferred_swap=` no log. Nunca elimina por swap.
4. **Grade de 4 bytes**: `pread` curto avança alinhado (cauda
   relida), e trechos pulados são contados e logados
   (`skipped_mincore=`/`skipped_pread=` nas linhas de fim e de
   abort da marca 1) — "done" não esconde região pulada.
5. **Legendas "E"**: `qcap_scan_2/3` nos 5 idiomas agora mandam
   tomar dano **E** atirar / curar **E** recarregar (idem logs
   `[scan] next:`), para achar vida+bala no mesmo teste.
6. **Retry + feedback**: estado de erro aceita novo toque e
   repete a mesma marca (legenda `qcap_scan_error` atualizada
   nos 5 idiomas); toque em qualquer estado dá toast. Ressalva
   restante: kill-switch `HP_CHEATS=0` não é visível ao Java,
   então a linha aparece como "parou" em vez de sumir (ver
   Riscos).
9. **Vazamentos/log**: OOM da marca 1 apaga o `.tmp`; overflow
   de regiões libera `g_regions` e não loga `strerror(errno)`
   velho (retorno distinto); `pthread_create` loga o código
   retornado.

Não mexido: regras duras, somente-leitura, `writes=off`,
diagnóstico `hp_hotfirst.txt` aprovado, sem bump de versão.
