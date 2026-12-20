# Nova versão 1.0.19/code 91 — chave fixa + auto-update + shader warmup + tela sobreposta

Preparado **local** na worktree `~/workspace/re7-chave-fixa-shader`,
branch `exp/chave-fixa-shader-warmup`, a partir de
`exp/visual-amarelo-slim` HEAD `7306df0` (1.0.18/code 90).
**Nada foi subido** (sem push/commit remoto); sobe só no "sobe"
do Eai, depois da revisão do agente 2. Nenhuma keystore/senha foi
gerada aqui.

## O que foi feito

### 1. Auto-update + chave fixa (integrado ao visual amarelo slim)
- `AppUpdater.java` (novo) + integração no `Launcher.java` via
  merge 3-way do trabalho de `re7-auto-update`, adaptado ao layout
  atual: botão **Verificar atualização** na mesma linha slim do
  botão GitHub e Configurações (mesmo estilo/altura). As 42
  configurações existentes, explicações, fundo slim e só-música
  foram mantidos (nenhuma removida; entrou 1 toggle novo, o do
  warmup, item 2).
- API do updater atualizada pro repo renomeado:
  `https://api.github.com/repos/lucasfrasco104-rgb/Biohazard-7-Android/releases/latest`.
- **Duas chaves fixas separadas** (ordem do Eai 2026-12-19):
  principal `RE7_KEYSTORE_*`/`RE7_KEY_*` e AOT/teste
  `RE7_AOT_KEYSTORE_*`/`RE7_AOT_KEY_*` — nunca a mesma keystore.
  Workflow tem input `variant` (`main` padrão; push de tag =
  principal) e **recusa** assinar o pacote principal com a chave
  AOT ou o pacote AOT (`.aot`) com a chave principal, conferindo
  o `applicationId`. Nesta branch (principal), `variant=aot`
  falha de propósito: a build AOT sai da branch AOT com o mesmo
  mecanismo.
- Updater da principal **nunca** oferece asset `-aot-`; o da AOT
  só oferece asset `-aot-`. Pacote, versionCode e certificado
  idêntico ao instalado continuam conferidos antes de instalar;
  download só no toque, check silencioso no máximo a cada 6h,
  PLAY cancela download / adia instalação verificada (detalhes em
  `AUTO_UPDATE_REPORT.md`, atualizado com repo novo + duas chaves).
- Workflow: presença dos 4 secrets da variante conferida logo
  após o audit (fail-fast, sem decodificar/imprimir valores);
  keystore decodificada e validada com `keytool` só imediatamente
  antes do build; removida em step `always()` depois do build.
  CI sem keystore = erro fatal; local sem keystore = erro, exceto
  opt-in explícito `RE2_ALLOW_EPHEMERAL_KEYSTORE=1` (APK de teste
  descartável, não instala por cima do de chave fixa). Senhas via
  env, nunca argv; fingerprint do certificado impresso no log.
- Bump novo e único: **1.0.19/code 91** (88/89/90/10090 não
  reusados).

### 2. Shader warmup profile-guided (honesto)
Investigação: quem grava as combinações usadas jogando é o
próprio DXVK (state cache + `vk_pipeline.cache` + shader cache,
por backend em `user/dxvk*_cache/`; pipeline cache já salvo a
cada tick de 2s, na pausa e na saída). Na abertura seguinte, os
workers do state cache do DXVK já pré-compilam essas combinações
em segundo plano — esse é o mecanismo existente e suportado; não
há API de progresso/cancelamento pra expor, e **nenhum patch
DXVK novo foi inventado**. GPL continua como estava (Mali+2.6.9
`gplAsyncCache=False` obrigatório intacto; padrão 3.2.1 +
FristOneRR, fallback 2.6.9 + rc17; `samplerLodBias=0.00`,
`useEarlyDiscard=False`, 5 flags tela-preta OFF, cache
`re2jit-v8`, sem ResizeBuffers/swapchain/re7.exe).

O que entrou de novo (`ShaderWarmup.java` + toggle em
Performance, padrão ligado, strings nos 5 idiomas):
- **Inventário**: na abertura do launcher e na volta do jogo
  (background, throttle 60s, nunca trava o JOGAR), grava
  `user/shader_warmup_inventory.txt` (atômico) com cada arquivo
  de cache por backend: tamanho + SHA-256 — prova no diagnóstico
  quais combinações gravadas existem pra abertura seguinte.
- **Backup atômico**: cada arquivo de cache ganha cópia
  `.warmup-bak` (tmp+rename, só quando o conteúdo muda), pra um
  crash/escrita truncada não apagar as combinações gravadas.
- **Restore**: arquivo principal ausente ou zerado é restaurado
  do backup antes da próxima abertura; arquivo não-vazio nunca
  é sobrescrito. Caches de backends diferentes nunca se misturam.
- **Log nativo** `[shader-warmup]` na abertura do jogo com
  dir/arquivos/bytes do backend efetivo (`RE2_SHADER_WARMUP=0`
  desliga log + bookkeeping; o cache do DXVK em si não muda).
- Sem promessa de FPS: área/combinação nova ainda compila na
  primeira vez; o ganho esperado é só não recompilar o que já
  foi gravado — a confirmar no celular.

### 3. Bug "tela atrás da outra no início" (causa NÃO provada)
Revisão do agente 2 conferiu o código base: o painel de
configurações **já nascia GONE** e o `selectSettingsTab(0)`
**já rodava antes do `setContentView`** com `navBtns` criado —
ou seja, o empilhamento de páginas descrito na primeira versão
deste relatório **não é provado como a causa** do que o Eai
viu; pode ser outra camada/animação do início. O que entrou é
defesa em profundidade, inofensiva e correta por construção:
- página 0 nasce VISIBLE, as demais **GONE antes** de entrar no
  host;
- `selectSettingsTab` não depende mais de `navBtns` pra
  visibilidade das páginas (só o estilo da sidebar é guardado);
- painel de configurações reafirmado **GONE** antes do
  `setContentView`, exceto na restauração explícita de estado
  (troca de idioma), que reabre na mesma aba de propósito.
Se a tela sobreposta continuar no celular, a causa é outra e
precisa de print/vídeo do início pra isolar — não chamar de
corrigido antes do teste dele.

### 4. Correções da revisão (agente 2, locais)
- **Trava variant/pacote enxerga `applicationIdSuffix`**: a
  branch AOT real mantém `applicationId = "ch.plum.re7recomp"`
  e soma `applicationIdSuffix = ".aot"` em outra linha; o grep
  original (só 1ª linha) assinaria o pacote AOT com a chave
  principal e recusaria `variant=aot` na branch certa. Corrigido
  e simulado nos dois `build.gradle.kts` (principal × AOT).
- **Restore de cache ausente**: o restore só iterava arquivos
  existentes, então primário **apagado** nunca era restaurado
  (só zerado). Agora itera os `.warmup-bak`.
- **Cópia atômica verificada**: tmp conferido por SHA-256 antes
  do rename (fonte mudou durante a cópia = descarta e mantém a
  cópia anterior); removido o fallback de sobrescrita direta,
  que quebrava a atomicidade justamente na falha. Passes do
  warmup sincronizados (sem `.tmp` compartilhado).
- **Nome do asset AOT**: o updater AOT só aceita
  `project-biohazard-aot-v...`; ao portar pra branch AOT, o
  `tools/build.sh` de lá precisa gerar esse nome (hoje, com
  `versionName "1.0.18-aot.1"`, geraria
  `project-biohazard-v1.0.18-aot.1-...`, que nenhuma variante
  oferece). Fica como requisito do porte, não desta branch.

## Arquivos
- Novos: `AppUpdater.java`, `ShaderWarmup.java`,
  `AUTO_UPDATE_REPORT.md`, este relatório.
- Alterados: `Launcher.java`, `Re7Activity.java`,
  `android/native/android_main.c` (só log de inventário),
  `AndroidManifest.xml` (`REQUEST_INSTALL_PACKAGES`),
  `android/app/build.gradle.kts` (1.0.19/91),
  `.github/workflows/build-lazy-apk.yml`, `build.sh`,
  `tools/build.sh`, strings ×5 (32 do updater + 2 do warmup).

## Validações (locais)
- `python3 tools/audit_clean_tree.py` → **AUDIT PASS** (327 files, revalidado na revisão).
- `git diff --check` → limpo. `sh -n build.sh tools/build.sh` → ok.
- XML: manifest + 5 `strings.xml` parseiam; paridade total
  (544 chaves em cada idioma, sem duplicadas/faltando/sobrando).
- Workflow YAML parseia. Referências `R.string` resolvem
  (`cancel`/`ok` são `android.R.string`).
- `tools/test_fetch_driver_pkg.py` → 12/12 PASS.
- **Sem JDK local**: Java não foi compilado aqui; prova de build
  é o CI depois do "sobe". Idem C nativo (sem NDK local).

## O que o Eai precisa fazer (uma vez, pra chave funcionar)
1. Gerar **DUAS** keystores separadas num computador confiável —
   uma pra principal, outra pra AOT/teste — com senhas fortes e
   diferentes. **Nunca reusar a mesma chave nas duas variantes**
   e nunca colar senha/chave no chat:
   ```sh
   keytool -genkeypair -v -keystore biohazard7-release.keystore \
     -alias biohazard7 -keyalg RSA -keysize 4096 -validity 10000
   keytool -genkeypair -v -keystore biohazard7-aot.keystore \
     -alias biohazard7aot -keyalg RSA -keysize 4096 -validity 10000
   ```
2. **Backup offline das duas, separados, em pelo menos 2 lugares
   cada** (ex.: pen drive + nuvem privada): arquivo `.keystore`
   + senhas + alias de cada uma, identificados (principal × AOT).
   Perder a chave = nunca mais atualizar aquela variante por
   cima; todo mundo teria que desinstalar de novo.
3. Cadastrar os **8 secrets** no repo que roda o workflow
   (Settings → Secrets and variables → Actions), só os nomes:
   `RE7_KEYSTORE_BASE64`, `RE7_KEYSTORE_PASSWORD`,
   `RE7_KEY_ALIAS`, `RE7_KEY_PASSWORD`,
   `RE7_AOT_KEYSTORE_BASE64`, `RE7_AOT_KEYSTORE_PASSWORD`,
   `RE7_AOT_KEY_ALIAS`, `RE7_AOT_KEY_PASSWORD`.
   Base64 de cada keystore numa linha (`base64 -w0 arquivo`),
   apagar o `.b64` depois de cadastrar. Sem os secrets da
   variante, o CI falha de propósito em segundos.
4. **Uma última desinstalação** (por variante): as builds atuais
   têm chave efêmera, então a primeira com chave fixa não instala
   por cima. Antes: backup dos saves em
   `Android/media/ch.plum.re7recomp/saves` (e dados/cache em
   `Android/data/ch.plum.re7recomp/files/`) pra fora das pastas
   do app; desinstala, instala a nova, restaura se precisar.
   Daí em diante atualiza por cima pelo botão no app.
5. Update in-app só chega de **release pública** do
   `Biohazard-7-Android` (`releases/latest`, asset
   `project-biohazard-vX.Y.Z-bCODE-hash.apk`; AOT:
   `project-biohazard-aot-v...`). Build de teste em artifact do
   Actions não chega pelo app.
6. O push do arquivo do workflow pode bater no **403 conhecido**
   (permissão `workflows` do token) — se acontecer, é permissão,
   não erro do código.

## Ressalvas
- Nada provado em CI/celular ainda: updater de ponta a ponta,
  warmup e correção da tela sobreposta só se confirmam com build
  verde + teste no aparelho (um teste essencial por vez).
- A branch AOT precisa receber o mesmo mecanismo (workflow +
  updater) pra usar os secrets `RE7_AOT_*`; aqui ficou o
  mecanismo e a trava anti-troca.
