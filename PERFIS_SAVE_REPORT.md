# Perfis de Save Isolados — relatório (item 1 da fila local)

Status: **implementado localmente, sem subir/push/build; bloqueante do
revisor corrigido** (ensure assíncrono + degradação sem journal, ver
"Correção do bloqueante" abaixo) **e os 3 furos da segunda revisão
fechados** (retry de adoção parcial, preflight de espaço combinado,
RuntimeException com journal bloqueante — ver "Segunda revisão"). Worktree
`~/workspace/re7-perfis-save`, branch `exp/perfis-save-isolados`, base
`exp/integra-tudo-0515` @ `def32f2` (0.5.15-exp/code 56). Alterações
**não commitadas**, aguardando o agente revisor.

## Version bump (obrigatório antes de qualquer build)

A versão continua `0.5.15-exp` / `versionCode 56`, idêntica à base.
**Antes de qualquer build desta fila é obrigatório bumpar
`versionName` + `versionCode` em `android/app/build.gradle.kts` e nunca
reusar o 56** num APK novo (o número exato decide a integração da fila;
se este item fosse o próximo build, seria 0.5.16-exp/57).

## Correção do bloqueante (revisor)

- `ensureSaveProfiles()` síncrono na main thread virou
  `ensureSaveProfilesAsync()`: adoção/migração/recuperação rodam em
  thread de fundo; `saveProfileBusy` (ligado antes da thread) gateia
  PLAY, backup manual/automático, import de cache e operações de
  perfil até terminar. PLAY também espera o primeiro ensure concluir
  (`saveProfileReady`), pois só ele sabe se há journal de um crash.
  Startup adiado enquanto busy: auto-import de cache e autostart
  rodam na conclusão do ensure, nessa ordem; auto-backup enfileirado
  durante o busy (ex.: retorno do jogo) roda depois, e o PLAY o
  cancela cooperativamente como antes. Ensure pedido durante
  import/backup/jogo fica pendente e é refeito na conclusão deles.
- **Degradação**: falha de adoção/migração/rebuild **sem journal**
  (exceção comum do núcleo) desativa os perfis (estado nulo, botões
  desligados, aviso `save_profile_degraded`) e **libera o PLAY** nos
  saves vivos intactos; retry no próximo `onResume`. Só falha de
  **recuperação de journal** (`SaveProfiles.JournalRecoveryException`:
  journal presente na entrada/saída do ensure ou da migração, journal
  sem metadados, alvo/origem do journal ausente) bloqueia o PLAY.
  Marcador é escrito antes da cópia de adoção: retry de adoção
  interrompida completa no mesmo perfil, sem duplicar.
- Ressalvas baratas: backup manual segura o gate durante o picker
  (`manualBackupRunning`, limpo no cancelamento) e reconfere
  `saveProfileBusy` na volta do picker; PLAY/operações/auto-backup
  ficam fora durante o backup manual. Import de cache gateia no
  caminho central (`startCacheImport`/`startCacheDownload`, além de
  picker/confirmações/auto-imports), pois diálogo pode sobreviver ao
  início de um ensure/troca e o backup pré-import lê os saves vivos.
- Espaço: preflight conta o **pico real** da cópia (crescimento já
  aplicado + temp do arquivo atual; adoção em perfil vazio = total,
  substituição mesmo-tamanho = 1 temp), não só o maior arquivo.
  Troca faz preflight das duas fases **antes** de journalar: sem
  espaço, falha sem journal (PLAY liberado) em vez de travar no meio.

## Segunda revisão (3 furos fechados)

1. **Retry de adoção parcial refaz o sync.** Antes: adoção que falhava
   no meio deixava a pasta isolada não-vazia e o retry a tratava como
   snapshot completo (só sincronizava se estivesse vazia) — perfil
   adotado incompleto. Agora toda adoção (`adoptLiveInto`, nos 4
   caminhos: primeira adoção, marcador órfão, perfil recuperado e
   marcador divergente com metadados) escreve o sentinel
   `.re7-adoption-pending` dentro da pasta do perfil **antes** da
   cópia e só remove depois do sync completo. Retry com sentinel
   refaz o sync inteiro mesmo com cópia parcial não-vazia (sem
   metadados e com metadados); sem sentinel, cópia não-vazia continua
   sendo snapshot completo de rebuild e **nunca** é sobrescrita a
   partir da pasta viva. Live vazia nunca sincroniza (apagaria a
   cópia isolada): sentinel é baixado e a cópia parcial vira o
   snapshot. Sentinel fora dos arquivos gerenciados (não copia entre
   perfis, não conta nas stats) e é carregado na migração
   fallback→mídia junto do journal.
2. **Preflight de espaço combinado.** Antes: snapshot e load eram
   conferidos **separados** contra o espaço livre — duas fases que
   cabiam sozinhas podiam estourar juntas (o crescimento retido do
   snapshot continua no volume durante o load), travando no meio com
   journal. Agora cada sync tem plano pico+líquido retido (líquido
   desconta obsoletos/`*.tmp` apagados no fim) e o preflight da troca
   exige `max(pico_snapshot, líquido_snapshot + pico_load) + margem`
   **antes** de journalar. Mesmo preflight combinado na migração
   fallback→mídia (perfil após perfil, antes da primeira cópia).
3. **RuntimeException com journal é bloqueante.** Antes: `ensure()`/
   migração só classificavam `IOException`; um `RuntimeException`
   (ex.: `SecurityException` listando pastas) durante a recuperação
   de journal escapava e o Launcher liberava o PLAY sobre a pasta
   viva rasgada. Agora `IOException | RuntimeException` passam pela
   mesma classificação (`classifyFailure`): journal presente na
   entrada/saída — ou impossível de verificar — vira
   `JournalRecoveryException` (PLAY bloqueado, journal mantido); sem
   journal, degrada como `IOException` comum (PLAY liberado, retry
   no `onResume`).

## Desenho

- A pasta viva do jogo **não muda**: `Android/media/ch.plum.re7recomp/saves`
  (`W64_SAVEDIR`, fallback `user/steam_saves`) continua sendo a cópia de
  trabalho do perfil **ativo**. Jogo, backup manual e AutoBackup leem do
  mesmo lugar de sempre.
- Cada perfil tem pasta isolada irmã: `Android/media/ch.plum.re7recomp/save_profiles/<id>/`
  (fallback `user/save_profiles/<id>/`), com metadados em
  `save_profiles/profiles.meta` e um marcador `.re7-active-profile`
  (dotfile; o jogo ignora dotfiles na contagem) dentro da pasta viva.
- **Perfil padrão**: na primeira abertura, os saves existentes são
  adotados (cópia verificada, pasta viva intacta) no perfil
  "Campanha Principal" (`default`), que nasce ativo.
- **Troca segura**: journal em `save_profiles/.profiles.journal`
  (snapshot → load → done). Primeiro a pasta viva é isolada na pasta do
  perfil anterior, **só depois** o perfil escolhido é carregado na pasta
  viva. O ativo nos metadados só muda após o load completo. Crash no
  meio: o próximo `ensure()` (assíncrono) refaz a fase interrompida a
  partir da fonte intacta (a fonte de cada fase nunca é mutada nela).
  Falha de recuperação de journal bloqueia o PLAY em vez de chutar de
  quem são os saves; falha sem journal só desativa os perfis.
- Cópia por arquivo: temp na pasta destino + fsync + SHA-256 conferido
  contra a fonte + rename; obsoletos só são apagados depois de todas as
  cópias verificadas. Arquivos gerenciados = arquivos planos regulares
  que o shim Steam grava (`win64_save_data000.bin` etc., `.bak` mantido);
  `*.tmp` em andamento nunca é copiado e o `*.tmp` velho do destino é
  removido na troca (jogo fechado). Subpastas não são tocadas (o shim
  achata os nomes; nada do jogo mora em subpasta).
- **Criar** (vazio, nome 1–48, sem duplicado), **renomear**,
  **alternar** (com confirmação explicando isolar-antes-de-carregar) e
  **excluir inativo** (com confirmação; ativo e último perfil são
  protegidos no núcleo, não só na UI). Exclusão via rename p/ trash +
  metadados + remoção, com recuperação de crash entre as etapas.
- Operações em thread de fundo; recusadas enquanto jogo/import/backup
  podem tocar os saves vivos. PLAY, backup manual, AutoBackup e import
  de cache também ficam fora durante uma troca.
- Metadados perdidos: reconstrói das pastas (arquivo de nome por perfil)
  + marcador da pasta viva; se nem marcador existir e houver saves
  vivos de origem desconhecida, eles são adotados num perfil novo em vez
  de sobrescrever um órfão. Perfis criados com a mídia indisponível
  (fallback) migram uma vez para junto dos saves acessíveis quando a
  mídia volta (fallback mantido como cópia).
- Backup manual e AutoBackup **não** incluem o marcador
  `.re7-active-profile` (restaurá-lo poderia identificar errado o dono
  dos saves vivos).

## UI (fotos do dono, mesmo estilo/paleta; fundo e música intactos)

- **Tela principal**: pill de vidro fina acima da linha Jogar
  agora/Esperar compilar — `● Perfil de save: Campanha Principal` —
  toque abre Settings → Tools. Dock, fundo animado/vídeo e música
  ambiente sem nenhuma alteração.
- **Settings → Tools** (depois de Backup dos saves, como na foto):
  cabeçalho `▣ PERFIS DE SAVE (VÁRIOS SLOTS)`, card "Perfil de Save
  Ativo" com nome/arquivos/tamanho + botão gradiente "⇄ Trocar perfil",
  card "Gerenciar perfis" com `+ Novo vazio` / `✎ Renomear` /
  `✕ Excluir`, card "Perfis disponíveis" (ativo verde ●, selecionado ◉,
  demais ○; toque seleciona), e nota com os caminhos reais de
  isolamento e da pasta viva. Mesmas cores/raios/linhas do sheet atual.
- Stats do ativo vêm da pasta viva (pode ser mais nova que o snapshot
  isolado até a próxima troca — por desenho, a pasta viva é a verdade do
  ativo); inativos mostram a pasta isolada. Stats refrescam ao voltar
  do jogo (`onResume`).
- Strings novas (31) nos **5 locales** (en, pt-BR, de, es, zh-CN), com
  paridade de chaves e formatadores conferida por script.
- **Não implementado** (estava na foto, fora da lista do item):
  "Clone Active" e "Export Selected". Decisão do revisor/dono se entram
  em item próprio.

## Arquivos

- `android/app/src/main/java/ch/plum/re7recomp/SaveProfiles.java` (novo,
  1150 linhas) — núcleo puro `java.io`, sem APIs Android, sincronizado;
  `JournalRecoveryException`/`hasJournal`, preflight de espaço por
  pico combinado, marcador + sentinel de adoção antes da cópia,
  classificação de falha incl. `RuntimeException`.
- `android/app/src/main/java/ch/plum/re7recomp/Launcher.java`
  (+758/−23) — pill no hero, seção em Tools, diálogos, gates de
  PLAY/backup/import, `ensureSaveProfilesAsync()` no `onCreate`
  (antes de autostart, que é adiado até concluir) e no `onResume`,
  degradação sem journal com PLAY liberado.
- `android/app/src/main/java/ch/plum/re7recomp/AutoBackup.java` (+6/−1) —
  marcador fora do backup automático.
- `android/app/src/main/res/values{,-pt-rBR,-de,-es,-zh-rCN}/strings.xml`
  (+31 cada).
- `tools/TestSaveProfiles.java` (novo) — testes host do núcleo.
- `PERFIS_SAVE_REPORT.md` — este relatório.

Nada de `ResizeBuffers`/swapchain/resolução/`re7.exe` foi tocado (diff só
em Java do launcher + strings). VRAM 1800 do preset, `gplAsyncCache=False`,
`minSwapchainLatency=False`, ADPF, caminho MP4 e `mali_crash_log.txt`
intactos — conferido por grep no diff (nenhuma linha adicionada cita
essas áreas) e nas constantes existentes.

## Testes locais / audit (sem build, como pedido)

- Núcleo (JDK 25 local):
  `javac SaveProfiles.java tools/TestSaveProfiles.java` +
  `java ch.plum.re7recomp.TestSaveProfiles` →
  **82 checks OK** (64 da primeira rodada + 18 da segunda revisão). Cobre: adoção do save existente, criar vazio, troca
  isolando anterior antes do load, `.bak` sem vazar entre perfis,
  `*.tmp` velho removido, subpasta preservada, `ensure()` nunca
  sobrescreve progresso vivo, renomear/duplicado/nome vazio, excluir
  ativo/último recusado, recuperação de journal nas 3 fases
  (snapshot/load/done), perda de metadados com/sem marcador, trash de
  exclusão interrompida, migração fallback→mídia, **classificação de
  falha** (adoção/migração sem journal = exceção comum/degradável,
  saves vivos intactos, retry completa sem duplicar perfil; journal
  com alvo ausente ou sem metadados e migração com journal =
  `JournalRecoveryException`/bloqueante), **pico de espaço**
  (destino vazio = total, mesmo-tamanho = 1 temp, crescimento+temp),
  **adoção parcial** (estado de crash com sentinel + 1 de 2 arquivos,
  sem e com metadados: retry completa o sync, sem duplicar, sentinel
  limpo; snapshot completo sem sentinel preservado no rebuild),
  **espaço combinado** (snapshot retém 200 + load pico 100 = 300, não
  max=200; líquido negativo por obsoleto apagado credita o pico) e
  **RuntimeException** (`SecurityException` injetada via subclass de
  `File`: sem journal degrada plain, com journal bloqueia — em
  `ensure()` e na migração).
- Parse de sintaxe Java (JavacTask) de `Launcher.java`, `AutoBackup.java`,
  `SaveProfiles.java`, `TestSaveProfiles.java` → OK. **Não houve
  compilação Android** (sem SDK local e build proibido neste item): a
  prova de compilação é o CI depois do bump. APIs novas usadas são
  antigas (`EditText`, `InputFilter`, `java.util.Base64`,
  `Files.isSymbolicLink` — API 26+, minSdk 29); `readAllBytes`
  (API 33) foi evitado de propósito.
- XML dos 5 locales parseia; 296 strings em cada um; chaves e
  formatadores idênticos entre locales; toda referência `R.string.*`
  nova existe.
- `python3 tools/audit_clean_tree.py` → **AUDIT PASS (192 files clean)**.

## Riscos / residuais para o revisor

1. **Sem prova em aparelho**: troca real com os saves do dono, adoção
   assíncrona na primeira abertura (PLAY gateado até concluir, sem
   travar a main thread) e o visual da pill/seção precisam do teste
   único no celular depois do build com bump: criar perfil vazio →
   trocar → jogar/salvar → voltar → trocar de volta e confirmar o save
   original intacto.
2. Rename-sobre-existente no FUSE da mídia: há fallback
   apagar+renomear; as janelas de crash foram desenhadas para o
   journal/marcador cobrirem (ver comentários no núcleo), mas só o
   aparelho prova o comportamento do volume dele.
3. Mídia indisponível depois de perfis criados na mídia: cai no
   fallback antigo (comportamento pré-existente dos saves); migração é
   só fallback→mídia. O marcador reconcilia a identidade quando a mídia
   volta, mas perfis só-da-mídia ficam invisíveis enquanto ela some.
4. Snapshot isolado do ativo fica defasado até a troca (por desenho);
   se a pasta viva for apagada por fora, o snapshot é o último estado
   isolado, não o último progresso. AutoBackup continua cobrindo a
   pasta viva.
5. Excluir o perfil padrão é permitido se ele estiver inativo (item
   pedia "excluir inativo"); ativo/último são sempre protegidos.
6. Tamanho na UI reusa `cacheSizeLabel` ("vazio"/"empty" para 0 bytes).

## Revisão independente + correções (2026-12-16)

Revisor independente apontou 3 bloqueantes; corrigidos e re-revisados:

1. **Jogo vivo em segundo plano**: `launchingGame` limpa no `onResume`,
   mas o processo `:game` pode seguir aberto salvando na pasta viva.
   Correção: `gameProcessAlive()` (`ActivityManager.getRunningAppProcesses`,
   processo próprio `<pkg>:game`) entra no gate de ensure e de operações;
   na saída normal o processo morre e o gate levanta sozinho.
2. **Pasta viva esvaziada por fora** (saves+marcador somem, isolados
   ficam): o ensure declarava ativo vazio e o primeiro snapshot destruía
   a única cópia. Correção: marcador ausente + live vazia + isolado
   não-vazio ⇒ restaura isolado→live (com e sem metadados). Delete dentro
   do jogo mantém o marcador e não ressuscita. Testes novos
   `externalWipeRestore` (3 cenários) — suíte host: **88 checks OK**.
3. **Durabilidade pós-rename**: fsync best-effort do diretório pai após
   rename/delete em `writeAtomic` (journal/meta/marcador), `copyVerified`,
   limpeza do journal e do sentinela de adoção — queda de energia não
   reverte a fase do journal (FUSE que recusa fsync de diretório é
   ignorado; ordem lógica p/ crash de processo já existia).
