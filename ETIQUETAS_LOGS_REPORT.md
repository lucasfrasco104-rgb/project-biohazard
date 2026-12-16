# Etiquetas Personalizadas nos Logs — relatório (item 3 da fila local)

Status: **implementado localmente, sem subir/push/build.** Worktree
`~/workspace/re7-etiquetas-logs`, branch `exp/etiquetas-logs`, base
`exp/integra-tudo-0515` @ `def32f2` (0.5.15-exp/code 56). Alterações
**não commitadas**, aguardando o agente revisor (regra dos dois agentes).

## Version bump (obrigatório antes de qualquer build)

A versão continua `0.5.15-exp` / `versionCode 56`, idêntica à base.
**Antes de qualquer build desta fila é obrigatório bumpar
`versionName` + `versionCode` em `android/app/build.gradle.kts` e nunca
reusar o 56** num APK novo (o número exato decide a integração da fila).

## Desenho

Antes não existia "log salvo": só Copiar/Exportar o `runtime.log` vivo.
Este item cria o retrato salvo etiquetável, sem mudar Copiar/Exportar:

- **Salvar**: em Tools → "Logs salvos e etiquetas" → "Salvar log atual
  com etiquetas" pede as etiquetas (separadas por vírgula; pré-preenche
  com as últimas usadas) e grava um retrato do mesmo payload do
  Exportar (`buildExportLog()`: header de diagnóstico + runtime.log +
  crash/extras + logcat) em `<userDir>/saved_logs/re7-log-AAAAMMDD-HHMMSS[-n].txt`,
  em thread de fundo. As etiquetas vão num sidecar `<base>.tags`
  (uma por linha) **e** numa linha `Log Tags: a, b` no topo do retrato,
  para o arquivo copiado/compartilhado dizer como foi etiquetado.
- **Sanitizar** (fronteira de segurança, núcleo `LogTags`): minúsculas,
  acentos removidos (NFD), tudo fora de `[a-z0-9_-]` colapsa para `-`,
  separadores das pontas cortados, máx. 32 chars/etiqueta e 8
  etiquetas/log, duplicadas removidas. `../../etc/passwd` vira
  `etc-passwd`; etiqueta nunca vira caminho. Sidecar adulterado é
  re-sanitizado na leitura, nunca confiado cru.
- **Filtro**: campo no diálogo, persistido (`log_tags_filter`, já
  sanitizado). Termos separados por vírgula = E (todos precisam
  casar); cada termo casa por substring de alguma etiqueta, sem
  diferenciar caixa/acento (`casa, mali` acha log com as duas).
  "Limpar filtro" volta a mostrar todos. O diálogo mostra as
  etiquetas em uso e "Mostrando X de Y logs salvos".
- **Gerenciar**: tocar num log salvo → Editar etiquetas (vazio limpa),
  Copiar log (final) (cauda limitada a 256 KB como o Copiar atual,
  com o cabeçalho de etiquetas **atual** no topo) ou Excluir
  (confirmação; apaga retrato + sidecar).
- **Limites sem perda silenciosa**: máx. 50 logs salvos e 16 MiB por
  retrato; ao atingir o teto, salvar é **recusado** com aviso (nunca
  apaga sozinho um log etiquetado de propósito). Escrita atômica
  (temp + fsync + rename) e operações do store sincronizadas; nome
  único mesmo salvando duas vezes no mesmo segundo.
- **Guards de caminho/symlink** (bloqueante do revisor, corrigido):
  só arquivos `.txt` filhos diretos de `saved_logs/` são
  listados/editáveis/excluíveis/copiáveis (conferência por caminho
  canônico **e** recusa de symlink em cada nível):
  - o próprio `saved_logs/` symlink (para pasta fora ou dangling)
    não é listado nem recebe escrita — antes o check canônico
    abençoava os filhos do alvo do link;
  - symlink de log/sidecar (mesmo apontando para dentro da pasta)
    não é listado/lido/escrito; limpar etiquetas/excluir remove só
    o link, nunca o alvo;
  - a escrita atômica usa temp **imprevisível e exclusivo**
    (`Files.createTempFile`, `.logtags-*.part`) + rename — o antigo
    `<alvo>.tmp` previsível podia ser plantado como symlink e o
    `FileOutputStream` escrevia através dele, fora da pasta;
    nome previsto ocupado por symlink dangling é pulado (`-2`);
  - **Copiar revalida na leitura** (`LogTags.copyText(dir, …)`):
    entrada trocada por symlink depois de listada (ou `saved_logs`
    trocado) é recusada com erro visível, nunca copia o alvo;
    o cabeçalho usa as etiquetas atuais do sidecar validado.

## UI (mesmo estilo; fundo e música intactos)

- Nova linha em **Settings → Tools**, logo depois de Exportar log,
  pelo mesmo `addSettingRow` (paleta/raios/linhas do sheet atual).
  Nenhuma alteração em fundo animado/vídeo, música ambiente, dock ou
  nas outras abas.
- Diálogo na paleta do sheet (`COL_CHARCOAL`/`COL_PANEL_ALT`/âmbar):
  explicação curta, etiquetas em uso, campo de filtro + Filtrar/Limpar,
  botão âmbar de salvar, contador e lista rolável de retratos
  (nome + data · tamanho · etiquetas). Diálogos de salvar/editar/
  excluir reusam o mesmo campo estilizado.
- Strings novas (30) nos **5 locales** (en, pt-BR, de, es, zh-CN),
  com paridade de chaves e formatadores conferida por script
  (295 strings em cada locale).

## Arquivos

- `android/app/src/main/java/ch/plum/re7recomp/LogTags.java` (novo,
  437 linhas) — núcleo puro Java (`java.io`/`java.nio.file`, API
  26+ ≤ minSdk 29), sem APIs Android: sanitizar/parse/formatar,
  filtro, store (salvar/listar/editar/excluir/copiar) com guards
  de caminho canônico + symlink (dir, entrada, sidecar, temp).
- `android/app/src/main/java/ch/plum/re7recomp/Launcher.java`
  (+335/−1) — botão em Tools, diálogo e fluxos; prefs
  `log_tags_filter`/`log_tags_last`; import de `EditText`.
- `android/app/src/main/res/values{,-pt-rBR,-de,-es,-zh-rCN}/strings.xml`
  (+30 cada).
- `tools/TestLogTags.java` (novo) — testes host do núcleo.
- `ETIQUETAS_LOGS_REPORT.md` — este relatório.

Nada de `ResizeBuffers`/swapchain/resolução/`re7.exe` foi tocado (diff
só em Java do launcher + strings; conferido por grep nas linhas
adicionadas). VRAM 1800 do preset, `gplAsyncCache=False`,
`minSwapchainLatency=False`, ADPF, caminho MP4 e `mali_crash_log.txt`
intactos. Copiar/Exportar log atuais sem mudança de comportamento.

## Testes locais / audit (sem build, como pedido)

- Núcleo (JDK 25 local `~/workspace/tools/jdk-25.0.5.1+2`):
  `javac LogTags.java tools/TestLogTags.java` +
  `java ch.plum.re7recomp.TestLogTags` → **101 checks OK**. Cobre:
  sanitização (caixa, acentos, `#`, traversal `../../`, `/`, `\`,
  controles, emoji, teto de 32), parse com dedupe e teto de 8,
  filtro (vazio, substring, E entre termos, sem acento/caixa),
  salvar/listar/filtrar/editar/limpar/excluir, cabeçalho no retrato,
  nome único no mesmo segundo, sidecar corrompido re-sanitizado,
  arquivo estranho ignorado, retrato >16 MiB recusado sem escrever,
  symlink para fora não listado/editável/excluível/copiável, arquivo
  fora da pasta recusado, teto de 50 recusando sem podar nada, e a
  regressão do bloqueante: symlinks plantados nos antigos nomes
  `<alvo>.txt.tmp`/`.tags.tmp` não são escritos através (vítima
  intacta, sem resíduo `.part`), `saved_logs` symlink/dangling
  recusado em listar/salvar/editar/excluir/copiar sem tocar a pasta
  alvo, alias interno e sidecar symlink recusados, nome dangling
  pulado, entrada trocada por symlink recusada no Copiar, e cópia
  normal com etiquetas atuais + cauda limitada.
- Parse de sintaxe Java (JavacTask) de `Launcher.java` e
  `LogTags.java` → OK. **Não houve compilação Android** (sem SDK
  local e build proibido neste item): a prova de compilação é o CI
  depois do bump. APIs novas são antigas (`EditText`,
  `java.text.Normalizer`, `java.nio.file` API 26+ ≤ minSdk 29).
- XML dos 5 locales parseia; 295 strings em cada um; chaves e
  formatadores idênticos entre locales; toda referência `R.string.*`
  nova existe (as únicas sem correspondente são `android.R.string.ok/cancel`).
- `python3 tools/audit_clean_tree.py` → **AUDIT PASS (192 files clean)**.

## Riscos / residuais para o revisor

1. **Sem prova em aparelho**: visual do diálogo, teclado sobre o
   sheet e o fluxo salvar→filtrar→editar precisam do teste único no
   celular depois do build com bump.
2. O cabeçalho `Log Tags:` **dentro** do retrato é o do momento de
   salvar; editar etiquetas atualiza o sidecar (fonte da verdade na
   lista/filtro) e o Copiar põe o cabeçalho atual no topo, mas o
   arquivo em disco mantém a linha antiga abaixo do header de
   diagnóstico. Reescrever o retrato inteiro a cada edição foi
   evitado de propósito (risco de rasgar um log grande).
3. Salvar durante o jogo/import não é gateado (só lê os logs, como o
   Exportar atual); o retrato pode pegar o `runtime.log` em escrita —
   mesmo comportamento do export existente.
4. `saved_logs/` fica em `<userDir>` (externo do app): some se o dono
   limpar os dados do app, como os demais logs. Sem teto de espaço
   além de 50×16 MiB teóricos (na prática o payload do export é
   ~poucos MB).
5. Filtro é substring, não etiqueta exata: filtrar `mal` casa
   `mali-g57`. Por desenho (busca rápida), documentado na dica do
   diálogo só como "filtrar por etiqueta".
6. Residual TOCTOU: as guardas fecham symlink plantado (dir,
   entrada, sidecar, temp, cópia), mas uma troca concorrente
   *durante* o check não é fechável em Java puro sem `openat`;
   fora do modelo de ameaça aqui (pasta externa do app, escrita
   sincronizada no store).
