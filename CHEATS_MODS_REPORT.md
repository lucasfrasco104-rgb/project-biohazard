# Cheats & Mods — relatório (programador; revisado, correções aplicadas)

Base: cópia isolada de `~/workspace/re7-amigo-1027`
(1.0.27-aot.1/code 10099) em `~/workspace/re7-cheats-mods`, sem
`.git`, sem o symlink `third_party`, sem nenhum
`.exe/.dll/.pak/.apk/.so` de jogo. Sem bump de versão, sem
commit/push/dispatch. Defaults existentes, opções, os 5 flags de
tela preta e `samplerLodBias=0.00`/`useEarlyDiscard=False` não
foram tocados (conferido no diff contra a base: a única menção a
flag é um comentário novo dizendo que `HP_DIRCACHE` continua OFF).

## Estado honesto dos cheats (leia primeiro)

**A infraestrutura está pronta; o efeito NÃO está ativo nem
provado.** Não há offsets/perfil de memória verificados no
workspace e esta tarefa proíbe arquivos do jogo, então nenhum
offset foi inventado e **nenhuma memória guest é escrita**. Ligar
um cheat hoje só registra a intenção: o runtime loga
`[cheats] requested=health,... profile=unverified writes=off` e
não faz mais nada (sem thread, custo zero com tudo desligado). A
aba avisa isso na tela, nos 5 idiomas.

O que falta para o efeito existir de verdade:

1. Offsets/perfil verificados a partir da análise do binário do
   próprio dono (ex.: Ghidra sobre a cópia dele) — RVA no módulo,
   cadeia de ponteiros se houver, tipo e janela de valores sãos
   por cheat.
2. Preencher `hp_cheat_profiles[]` em `runtime/src/hp_cheats.h`
   com esse perfil marcado `verified` só depois de evidência no
   celular, e ligar o loop de freeze atrás de
   `hp_cheats_writes_allowed()` + `hp_cheat_entry_valid()` +
   `hp_cheat_ptr_valid()`/`hp_cheat_value_in_range()` (já
   implementados e testados no host).
3. Teste no celular, um cheat de cada vez, com backup do save.

Mods `.pak`, ao contrário, são funcionais de ponta a ponta (ver
abaixo), sujeitos ao teste no celular.

## O que foi feito

### Aba nova (Launcher.java)
- Página **"Cheats & Mods"** entre Ferramentas e Menu rápido, nos
  dois navs (hero e painel): páginas Tools=4 (inalterado, o botão
  de perfil do hero continua abrindo 4), Cheats=5, Quick=6.
  `settingsTabLabelRes/Sub/Header`, os 3 arrays de nav e
  `selectSettingsTab` corrigidos; linhas do Quick renumeradas
  `pages[5]`→`pages[6]`.
- Sidebar com 8 itens: altura da linha 34dp→30dp e margem 2→1 nos
  dois navs (8×31=248dp < 7×36=252dp de antes), visual amarelo
  slim intacto.
- Aviso visível no topo da aba: experimental, vale na próxima
  abertura, backup do save, eventos roteirizados podem matar,
  efeito não comprovado (perfil pendente).
- Toggles default OFF persistidos (`cheat_health`, `cheat_ammo`,
  `cheat_no_reload`, `cheat_items`, `cheat_high_damage`), cada um
  com caption: Vida infinita; Munição infinita; Sem recarregar;
  Itens infinitos; Dano alto (inimigos fracos). Botão
  **"Desligar todos os cheats"**.
- Fiação: prefs → extras no launch (`cheat_*`) + linha de log
  `[settings] cheats health=.. ammo=.. no_reload=.. items=..
  high_damage=..` → `Re7Activity` lê extra ou pref →
  `nativeSetenv HP_CHEAT_HEALTH/AMMO/NO_RELOAD/ITEMS/HIGH_DAMAGE`
  = `1`/`0`.

### Runtime nativo — cheats (hp_cheats.h/.c, core.c)
- `hp_cheats_init()` chamado uma vez em `w64_run_entry` (o
  `hp_cheats.c` entra pelo glob `runtime/src/*.c` do CMake e do
  build host; nenhum registro manual necessário).
- Lê os envs uma vez; tudo off = retorno imediato, sem log e sem
  thread. Algo ligado =
  `[cheats] requested=<lista> profile=unverified writes=off ...`.
- Kill-switch `HP_CHEATS=0` (qualquer valor presente não-afirmativo)
  força tudo off, mesmo com toggles ligados.
- Estrutura de perfil/freeze genérica e testável (entrada com
  bit, RVA, cadeia de ponteiros ≤4, tipo u8/i32/u32/f32, valor de
  freeze e janela de sanidade; validação de ponteiro/faixa/RVA),
  com **tabela vazia** — plugar offsets verificados depois não
  exige reescrever a fiação.

### Mods .pak (ModManager.java + Launcher)
- Botão **Importar mod (.pak)** via SAF (`ACTION_OPEN_DOCUMENT`,
  request `PICK_MOD=7`, mesmos padrões de picker/cópia do
  Launcher). Valida extensão `.pak` e tamanho > 0 (nome/tamanho
  do documento antes, bytes copiados depois).
- Copia para `userDir/game_overlay/re_chunk_000.pak.patch_NNN.pak`,
  NNN = maior patch existente (gameDir + overlay) + 1, mínimo 002,
  máximo 999, sem reutilizar buraco (ordem de carga = importado
  por último vence). Temp no overlay + move simples no mesmo
  diretório, sem `REPLACE_EXISTING` e sem `ATOMIC_MOVE` (com
  `ATOMIC_MOVE` o provider pode usar `rename(2)` e sobrescrever
  em silêncio): destino existente vira erro
  (`FileAlreadyExistsException`), nunca sobrescreve patch
  oficial/manual; falha apaga o temp; se o registro falhar, o
  patch é revertido.
- Metadados em `userDir/mods_installed.txt`
  (`patchFile TAB tamanho TAB dataMs TAB nomeOriginal`).
- A aba lista os importados (`nome original -> patch_NNN
  (tamanho)`); **Remover mods importados** apaga só os arquivos
  nomeados no registro dentro do overlay (nome validado como
  patch, basename apenas) e limpa o registro; patch
  oficial/manual nunca é tocado. Status + toast em sucesso/erro.
- `ModManager.java` é Java puro (sem Android), testável no host.

### Runtime — enumeração enxerga o overlay (hp_dir_merge.h, k32_file.c)
- Antes: abrir por nome já preferia o overlay
  (`w64_host_path`), mas listar `C:\Game` mostrava um diretório
  só — um `patch_NNN.pak` só no overlay era invisível para a
  varredura de patches do guest.
- Agora `FindFirstFile/FindNextFile` **e** `NtQueryDirectoryFile`
  mesclam game dir + overlay correspondente (mesmo subpath,
  dedupe case-insensitive, overlay vence — é o arquivo que uma
  abertura pelo nome entregaria). Fora da árvore `C:\Game` não há
  counterpart e o comportamento antigo é exato (streaming/wave13).
  Leitura fresca dos dois lados, sem depender do cache wave13
  (`HP_DIRCACHE` continua OFF obrigatório).
- `NtQueryDirectoryFile` era viável e foi feito com o mesmo
  snapshot merged (mask/single/restart/buffer-cheio preservados:
  entrada que não cabe não é consumida). Detalhe: o handle de
  diretório pode apontar para qualquer um dos lados (a tradução
  de nome prefere overlay existente); a lógica de counterpart
  decide qual é base e qual é overlay.
- Lógica pura extraída em `hp_dir_merge.h` (merge/dedupe +
  counterpart com fronteira de `/`, raízes relativas do host nunca
  mesclam), testada no host.
- Custo: `FindFirstFile`/`NtQueryDirectoryFile` em diretório da
  árvore do jogo agora lê+stat os dois lados (snapshot). É
  enumeração, não caminho quente de frame; diretório do jogo tem
  dezenas de entradas.

### Strings
- 35 chaves novas nos 5 locales (`values`, `values-de`,
  `values-pt-rBR`, `values-zh-rCN`, `values-es`), traduções
  reais (só "Cheats & Mods" igual), chaves e format specifiers
  idênticos — paridade conferida por script (587 chaves/locale).

## Arquivos

Novos:
- `android/app/src/main/java/ch/plum/re7recomp/ModManager.java`
- `runtime/src/hp_cheats.h`, `runtime/src/hp_cheats.c`
- `runtime/src/hp_dir_merge.h`
- `tools/test_cheats_mods.c`, `tools/TestModManager.java`,
  `tools/test_mod_numbering.py`
- `CHEATS_MODS_REPORT.md` (este)

Alterados:
- `Launcher.java` (aba, toggles, SAF, extras, log, sidebar)
- `Re7Activity.java` (extras/prefs → `HP_CHEAT_*`)
- `runtime/src/core.c` (include + `hp_cheats_init()`)
- `runtime/src/k32_file.c` (merge em Find/NtQuery)
- 5× `strings.xml` (+35 chaves cada)

## Como os mods funcionam

1. Usuário escolhe um `.pak` na aba; ele vira o próximo
   `patch_NNN` no overlay (arquivos do jogo intactos).
2. Na próxima abertura, a varredura de patches do guest lista
   `C:\Game` já mesclado com o overlay, vê o `patch_NNN` e abre
   pelo nome — a tradução entrega o arquivo do overlay.
3. Como o NNN é maior que todos os existentes, o mod carrega
   depois dos patches oficiais (e de mods importados antes).
4. Remover apaga só os registrados; o jogo volta ao estado
   anterior sem tocar nos arquivos originais.

## Riscos

- **Save**: cheat (quando existir efeito) e mod podem corromper
  save; a aba manda fazer backup antes. Eventos roteirizados
  podem matar mesmo com vida infinita.
- **Mod incompatível/quebrado**: pode fechar o jogo, quebrar
  textura/cena ou travar no loading. Recuperação = remover na
  aba (ou apagar o `patch_NNN` do overlay + `mods_installed.txt`).
- **Ordem de patch**: importado depois vence; dois mods que
  mexem no mesmo arquivo, o último importado manda. Remover um
  do meio não renumera os outros (buraco é inofensivo; o próximo
  import continua acima do maior).
- **Cheats sem efeito por enquanto**: ligar não muda o jogo; só
  o log registra. Não confundir "ligado" com "funcionando".
- Enumeração merged lê os dois diretórios a cada listagem da
  árvore do jogo (custo pequeno, fora do frame).

## Testes locais (resultados)

- `cc -fsanitize=address,undefined tools/test_cheats_mods.c` →
  **ALL OK** (parse de env, kill-switch, validação de
  perfil/ponteiro/faixa, tabela vazia = writes off, merge/dedupe
  overlay-vence, counterpart dentro/fora da árvore).
- `python3 tools/test_mod_numbering.py` → **ALL OK** (equivalente
  da numeração/registro; ver limitação abaixo).
- Paridade de strings dos 5 locales (script XML: chaves +
  specifiers) → **PASS**, 587 chaves/locale.
- `gcc -fsyntax-only -Wall` em `hp_cheats.c`, `k32_file.c`,
  `core.c` → OK (só warning pré-existente de `cpu64.h`).
- `python3 tools/audit_clean_tree.py` → **não roda nesta cópia**:
  ele exige repositório git (`git ls-files`) e a cópia é sem
  `.git` por ordem da tarefa. Rodei o equivalente por varredura
  (mesmas extensões/dirs/padrões): **PASS** (357 arquivos).
- **Java não compilou localmente: não há JDK/Android SDK neste
  host** (`javac`/`java` ausentes). `tools/TestModManager.java`
  ficou pronto para rodar onde houver JDK; a numeração foi
  exercitada pelo equivalente em Python, que não prova o Java.
  A prova do Java/APK é a CI, depois do "sobe" do dono.

## Um teste único pro celular (quando houver build autorizada)

Com backup do save feito: abrir **Cheats & Mods**, ligar só
**Vida infinita**, importar um `.pak` de mod conhecido, fechar e
abrir o jogo uma vez, jogar ~5 min e mandar o log. Conferir no
log: `[settings] cheats health=1 ...`, `[cheats]
requested=health profile=unverified writes=off` (efeito do cheat
ainda NÃO esperado) e o mod visível/carregado (efeito do mod no
jogo). Depois remover o mod na aba e confirmar que a lista
esvazia. Um teste só cobre aba, fiação, log, import, enumeração
merged e remoção.

## Revisão e correções (rodada de correção)

O revisor aprovou com ressalvas; os defeitos apontados foram
corrigidos sem mudar mais nada:

1. **Move do patch sem `ATOMIC_MOVE`** (`ModManager.install`):
   move simples no mesmo diretório, sem `REPLACE_EXISTING`;
   `FileAlreadyExistsException` vira erro reportado e nada é
   sobrescrito (padrão do `DiagnosticPackage`). Em
   `writeRegistry`, fallback `AtomicMoveNotSupportedException`
   → move com `REPLACE_EXISTING` (precedente `LogTags`).
2. **Import concorrente após recriação da Activity**:
   `modImporting` agora é `static` no Launcher (padrão da
   conversão de cutscenes), `install`/`removeImported` são
   `synchronized` no `ModManager` e o `onResume` chama
   `refreshModsList()`.
3. **Registro ilegível**: `install`/`removeImported` leem o
   registro de forma estrita (`readRegistryStrict`) antes de
   tocar em qualquer patch ou no próprio registro; registro
   existente mas ilegível = `IOException` reportada (import:
   status/toast de falha; remoção: nova string
   `status_mods_registry_unreadable` nos 5 locales), registro
   preservado, nada sobrescrito/apagado. A lista da UI
   (`listImported`) continua tolerante.
4. **Counterpart com raízes aninhadas** (`hp_dir_merge.h`):
   quando gamedir e overlay casam os dois (userdir dentro do
   gamedir ou gamedir dentro do overlay), vale o match de raiz
   mais longa. Casos aninhados adicionados ao
   `tools/test_cheats_mods.c`.
5. **Captions dos cheats** nos 5 locales não afirmam efeito
   como fato: forma "feito para … (efeito ainda não
   comprovado)" equivalente em cada idioma, mesmas chaves e
   specifiers.
6. **Miudezas**: loop de cópia trata `read()==0` com `continue`
   e guarda anti-spin (1024 leituras zeradas seguidas = erro);
   `parseRegistry` só marca duplicado depois de validar
   tamanho/data (espelhado no `tools/test_mod_numbering.py`,
   com caso novo); import não usado `FileInputStream` removido
   do `ModManager`; tamanho < 1 MB exibe KB (e < 1 KB, bytes)
   em vez de `0.0 MB` (`cacheSizeLabel`, compartilhado com os
   rótulos de cache).

Testes desta rodada (resultados reais): C com
`cc -fsanitize=address,undefined tools/test_cheats_mods.c` →
**ALL OK** (inclui os casos aninhados novos);
`python3 tools/test_mod_numbering.py` → **ALL OK** (inclui o
caso de duplicado após linha inválida); paridade de strings
dos 5 locales → **PASS**, 587 chaves/locale;
`gcc -fsyntax-only -Wall -Iruntime/include -Iruntime/src` em
`k32_file.c`/`hp_cheats.c`/`core.c` e no header isolado → OK;
varredura clean-tree equivalente (sem `.git` nesta cópia) →
**PASS** (357 arquivos). Java continua sem JDK neste host:
conferido por leitura/grep (imports usados, `synchronized`,
`static`, chaves novas presentes nos 5 locales); a prova do
Java/APK segue sendo a CI após o "sobe" do dono.

Estado honesto inalterado: **cheats sem efeito ativo nem
provado** (só registram intenção no log) e **mods `.pak`
pendentes de teste no celular**.

## Pendente

- Re-revisão das correções pelo segundo agente, se ele quiser
  conferir (a revisão original aprovou com as ressalvas abaixo).
- Build/CI e teste no celular só com "sobe" do dono (sem bump
  feito aqui; a build autorizada bumpa versão/código como sempre).
- Perfil de memória verificado para os cheats terem efeito
  (offsets da análise do binário do dono + evidência no celular).
