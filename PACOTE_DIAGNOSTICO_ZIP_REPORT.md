# Pacote de Diagnóstico .zip em Tools — relatório (item 4 da fila local)

Status: **implementado localmente, sem subir/push/build.** Worktree
`~/workspace/re7-pacote-zip` (criado nesta tarefa, não existia), branch
`exp/pacote-diagnostico-zip`, base `def32f2` (0.5.15-exp/code 56).
Alterações **não commitadas**, aguardando o agente revisor (regra dos
dois agentes).

## Version bump (obrigatório antes de qualquer build)

A versão continua `0.5.15-exp` / `versionCode 56`, idêntica à base.
**Antes de qualquer build desta fila é obrigatório bumpar
`versionName` + `versionCode` em `android/app/build.gradle.kts` e nunca
reusar 54/55/56** num APK novo (o número exato decide a integração).

## Desenho

Botão novo em **Settings → Tools** ("Pacote de diagnóstico (.zip)"),
depois de Backup dos saves, pelo mesmo `addSettingRow` (mesma paleta/
raios/linhas do sheet). Um toque gera **um zip pronto pra mandar** em
`Android/media/<pkg>/diagnostics/re7-diagnostico-AAAAMMDD-HHMMSS[-n].zip`
(irmã de `saves/` e `backups/`, visível no USB; fallback
`userDir/diagnostics`), em thread de fundo, botão desabilitado enquanto
gera. Ao terminar: status com nome+tamanho e **diálogo com o caminho
completo + botão "Copiar caminho"** (clipboard). Falha vira status com
a causa, sem zip pela metade.

Conteúdo do zip (nomes de entrada fixos, nada do usuário vira caminho):

- `MANIFEST.txt` — gerado em, app/versão, conteúdo com tamanhos,
  truncamentos e **o que faltou** (log/crash/etiquetas ausentes são
  explicados, nunca silenciosos).
- `config_snapshot.txt` — header de diagnóstico existente
  (`appendDiagnosticHeader`: versão, aparelho, settings, driver, JIT,
  último backup, verdict da sessão) + **todas as prefs do launcher**
  ordenadas (chave com cara de credencial — token/password/secret/
  api_key — sai como `(omitido)`) + caminhos (user/save/backup/
  diagnostics/game).
- `resumo.txt` — resumo da última sessão em linguagem simples
  (duração, render, presents/FPS, travamentos, spikes, térmica,
  memória, JIT, fatais), parseado com o `LogSummary` existente da
  mesma cauda que vai no zip; só seções que o log registrou, sem
  promessa de FPS. Sem log, explica e pede pra jogar uma vez.
- `runtime.log` — cauda **crua** (fiel pra diagnóstico), teto 8 MiB.
- `mali_crash_log.txt` — cauda crua, teto 1 MiB; sem ele, `stderr.log`
  entra com o próprio nome (mesma regra do Copiar/Exportar).
- `etiquetas.txt` — **só se houver etiqueta**: sidecars do item 3
  (`<userDir>/saved_logs/*.tags`, por log + união sem duplicar) e/ou
  prefs `log_tags_last`/`log_tags_filter` lidas por nome — funciona
  antes e depois do item 3 integrar, sem depender da classe dele.
  Sem etiqueta nenhuma, a entrada não existe e o manifest diz isso.

Saves, cache JIT e arquivos do jogo **não** vão no zip (dito no
manifest e no diálogo). Só leitura nas fontes: nenhuma configuração,
save ou cache é tocado, e nada é apagado pra abrir espaço (pacotes
antigos ficam; cada um é limitado pelos tetos acima).

## Segurança / robustez (núcleo `DiagnosticPackage`, Java puro)

- Escrita atômica: temp imprevisível e exclusivo
  (`Files.createTempFile`, `.diag-*.part`) na pasta destino + fsync +
  rename pra nome único (mesmo segundo vira `-2`, nunca sobrescreve);
  falha apaga o temp.
- Symlink não é seguido em nenhuma fonte (`runtime.log`,
  `mali_crash_log.txt`/`stderr.log`, sidecar `.tags`, pasta
  `saved_logs/` inteira) — a peça é excluída e o manifest registra o
  motivo. Pasta destino symlink é recusada com erro visível.
- Tetos: runtime 8 MiB, crash 1 MiB, textos 256 KiB (com nota de
  truncado dentro da entrada), sidecars máx. 50 × 4 KiB, parse do
  resumo máx. 4 MiB (mesmo teto do diálogo de resumo). Arquivo vazio
  entra com 0 bytes ("existia mas vazio" fica visível); ausente/
  ilegível não derruba o pacote.
- Snapshot montado na thread de fundo reusando o mesmo caminho do
  Exportar log (`buildExportLog` já roda fora da main thread).

## UI (mesmo estilo; fundo e música intactos)

- Só uma linha nova em Tools pelo `addSettingRow` existente; diálogo
  padrão do app (mesmo padrão do resumo da sessão, com copiar).
  Nenhuma alteração em fundo animado/vídeo, música ambiente, dock,
  hero ou outras abas. Gate de ocupado igual ao Backup dos saves
  (`setBusy`) + trava própria contra toque duplo.
- Strings novas (8) nos **5 locales** (en, pt-BR, de, es, zh-CN),
  paridade de chaves e formatadores conferida por script
  (273 strings em cada locale; base 265 + 8).

## Arquivos

- `android/app/src/main/java/ch/plum/re7recomp/DiagnosticPackage.java`
  (novo) — núcleo puro (`java.io`/`java.nio.file`, API 26+ ≤ minSdk
  29), sem APIs Android: montar zip, caudas com teto, resumo,
  etiquetas, manifest, guards de symlink.
- `android/app/src/main/java/ch/plum/re7recomp/Launcher.java`
  (+120/−1) — botão em Tools, `diagnosticsDir()`, snapshot de config,
  fluxo gerar→diálogo→copiar caminho, gate em `setBusy`.
- `android/app/src/main/res/values{,-pt-rBR,-de,-es,-zh-rCN}/strings.xml`
  (+8 cada).
- `tools/TestDiagnosticPackage.java` (novo) — testes host do núcleo.
- `PACOTE_DIAGNOSTICO_ZIP_REPORT.md` — este relatório.

Nada de `ResizeBuffers`/swapchain/resolução/`re7.exe` foi tocado (diff
só em Java do launcher + strings; conferido por grep nas linhas
adicionadas). VRAM 1800 do preset, `gplAsyncCache=False`,
`minSwapchainLatency=False`, ADPF, caminho MP4 e `mali_crash_log.txt`
intactos. Copiar/Exportar/Resumo/Backup atuais sem mudança.

## Testes locais / audit (sem build, como pedido)

- Núcleo (JDK 25 local `~/workspace/tools/jdk-25.0.5.1+2`):
  `javac LogSummary.java DiagnosticPackage.java tools/TestDiagnosticPackage.java`
  + `java ch.plum.re7recomp.TestDiagnosticPackage` → **43 checks OK**.
  Cobre: pacote completo (conjunto exato de entradas, corpos, resumo
  com duração/presents/travamento/térmica, manifest completo),
  etiquetas de sidecars com união sem duplicar + prefs, nome único no
  mesmo segundo sem tocar o primeiro e sem resíduo `.part`, celular
  vazio (sem log/crash/etiqueta ainda gera, manifest explica cada
  falta), fallback `stderr.log` com o próprio nome, runtime gigante
  com cauda limitada mantendo o fim + notas de truncamento, symlinks
  de log/crash/sidecar/`saved_logs`/destino recusados sem vazar
  conteúdo de fora, e config gigante limitada com nota.
- Parse de sintaxe Java (JavacTask) de `Launcher.java` e
  `DiagnosticPackage.java` → OK. **Não houve compilação Android**
  (sem SDK local e build proibido neste item): a prova de compilação
  é o CI depois do bump. APIs novas são antigas (`AlertDialog`,
  `ClipboardManager`, `java.nio.file` API 26+ ≤ minSdk 29).
- XML dos 5 locales parseia; 273 strings em cada um; chaves e
  formatadores idênticos entre locales; toda referência `R.string.*`
  nova existe.
- `python3 tools/audit_clean_tree.py` → **AUDIT PASS**.

## Riscos / residuais para o revisor

1. **Sem prova em aparelho**: visual da linha/diálogo, caminho real em
   `Android/media/.../diagnostics` e o copiar precisam do teste único
   no celular depois do build com bump.
2. Pacotes antigos **não são podados** (de propósito, igual ao item 3:
   nada some sozinho). Cada pacote é ≤ ~9 MiB de conteúdo; se acumular,
   o dono apaga na pasta `diagnostics/` — uma poda futura precisa do
   "sim" dele.
3. Gerar durante o jogo/import não é gateado além do `setBusy` do
   launcher (só lê os logs, como o Exportar atual); a cauda pode pegar
   o `runtime.log` em escrita — mesmo comportamento do export.
4. O snapshot inclui todas as prefs (menos as com cara de
   credencial): hoje são só settings de launcher, mas um pref futuro
   sensível com nome fora da lista (token/password/secret/api_key)
   entraria — vale revisitar a lista se nascer pref nova sensível.
5. Residual TOCTOU igual ao item 3: guards fecham symlink plantado,
   troca concorrente durante o check não é fechável em Java puro sem
   `openat`; fora do modelo de ameaça (pasta externa do app).
6. Integração com os itens 1–3: este item lê etiquetas por
   caminho/pref (não importa `LogTags`), então não conflita em código;
   o único ponto de contato na integração é a ordem das linhas em
   Tools e as strings (chaves novas não colidem com as dos itens 2/3).
