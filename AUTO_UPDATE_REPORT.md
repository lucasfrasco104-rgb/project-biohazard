# Atualização in-app + keystore fixa — como funciona e o que o Eai precisa fazer

Preparado local (sem push/commit, sem bump de versão — bump só no "sobe").
Objetivo: o Biohazard 7 se atualizar sozinho a partir da release pública e
toda build sair assinada com **a mesma chave**, pra instalar por cima sem
desinstalar e sem perder saves/dados.

## Como funciona no app

- Botão **"Verificar atualização"** ao lado do botão do GitHub no launcher
  (mesmo estilo glass; dock/fundo/música intactos). PLAY durante o
  download **cancela o download** (status claro ao voltar do jogo;
  APK já baixado íntegro é reaproveitado no próximo toque); PLAY com
  atualização já baixada/verificada **adia a instalação** pra quando
  voltar ao launcher — nada instala nem aparece prompt com o jogo
  rodando. Só na janelinha em que a instalação já foi confirmada pro
  sistema (prompt na tela/iminente) o PLAY espera o prompt resolver.
  Durante a atualização, import/cache/pickers que usam a mesma
  barra/status ficam bloqueados (e vice-versa).
- Ao abrir, check silencioso no máximo a cada 6h (SharedPreferences).
  Nada baixa sem toque.
- O check consulta
  `https://api.github.com/repos/lucasfrasco104-rgb/Biohazard-7-Android/releases/latest`
  e escolhe só o asset `project-biohazard-v*.apk` (variante `-aot-`
  nunca é oferecida). A versão/code vêm do **nome
  do asset** (`-vX.Y.Z-bCODE-`), nunca só da tag (tag pode ser qualquer,
  ex. `Re7att`). Asset sem code legível = atualização não é oferecida.
- Só oferece se `code > versionCode instalado`. Botão vira
  "Atualização vX disponível — toque p/ baixar".
- Toque baixa pra `cacheDir/updates/` (`.part` + rename, progresso no
  status/barra existentes, botão cancelar funciona), confere tamanho e
  SHA-256 (digest do GitHub, quando presente) e reaproveita download já
  íntegro sem baixar de novo. Download não é retomável: cancelou, baixa
  do zero na próxima (arquivo completo íntegro é reaproveitado).
- Antes de instalar, confere no APK baixado: `packageName` igual ao do
  app, `versionCode` maior que o instalado e igual ao do nome do asset, e
  **certificado(s) de assinatura idêntico(s) ao do app instalado**.
  Divergiu qualquer coisa = recusa com mensagem clara, nada instala.
  (Igualdade exata de certificados: rotação de chave v3 não é suportada
  de propósito — a chave é fixa.)
- Instalação via `PackageInstaller` (install por cima, dados mantidos,
  sem uninstall). Na primeira vez o Android pede a permissão
  "instalar apps desconhecidos" pra este app (1x só): o app guia pra
  tela de configurações e retoma sozinho ao voltar; depois ainda aparece
  a confirmação normal do sistema. O processo pode reiniciar durante a
  atualização — é normal.

## Limitações honestas

- Só chega atualização de **release pública** do repo
  `Biohazard-7-Android` (`releases/latest` ignora draft e prerelease).
  Build de teste em artifact do Actions **não** chega pelo app — pra
  testar o updater de ponta a ponta, precisa publicar uma release com
  code maior que o instalado.
- API do GitHub sem login tem limite (60 req/h por IP): check manual
  repetido pode tomar "limite do GitHub atingido" por um tempo.
- O nome do asset precisa manter o padrão
  `project-biohazard-vX.Y.Z-bCODE-hash.apk`.

## Keystore fixa no CI

Secrets necessários no repo que roda o workflow
(Settings → Secrets and variables → Actions), só os nomes:

| Secret | Conteúdo |
|---|---|
| `RE7_KEYSTORE_BASE64` | arquivo da keystore em base64 (uma linha) |
| `RE7_KEYSTORE_PASSWORD` | senha da keystore |
| `RE7_KEY_ALIAS` | alias da chave |
| `RE7_KEY_PASSWORD` | senha da chave |

O workflow (`.github/workflows/build-lazy-apk.yml`) roda o audit primeiro
e confere logo em seguida só a **presença** dos 4 secrets (falha em
segundos se faltar algum, sem imprimir valores e sem decodificar nada).
A keystore só é decodificada pra `work/release.keystore` (gitignored;
`*.keystore`/`*.jks` também estão no `.gitignore`) e validada com
`keytool` **imediatamente antes do build** — a chave decodificada não
fica no runner durante os steps longos de teste/download —, builda com
`RE2_KEYSTORE=/w/work/release.keystore` (caminho dentro do Docker) e
remove a keystore num step `always()` logo depois do build.

Build local via `./build.sh` (Docker): o repo é montado em `/w` e só
ele existe dentro do container, então a keystore local precisa estar
**dentro do repo** (ex.: `work/release.keystore`, gitignored, nunca
commitar) e ser passada pelo caminho do container:
`RE2_KEYSTORE=/w/work/release.keystore` (+ senhas/alias no ambiente).
Caminho do host fora do repo não existe dentro do `/w` e o build
falha na checagem da keystore.

`tools/build.sh` não gera mais chave efêmera em silêncio: em CI sem
`RE2_KEYSTORE` é erro fatal antes de compilar; local sem keystore também
é erro, exceto opt-in explícito `RE2_ALLOW_EPHEMERAL_KEYSTORE=1` pra APK
de teste descartável (esse APK não instala por cima do assinado com a
chave fixa). Depois de assinar, o log imprime o fingerprint SHA-256 do
certificado (`apksigner verify --print-certs`) pra conferir que é sempre
a mesma chave — anota esse fingerprint e compara a cada release.

Nota: o arquivo do workflow tem o gate 403-preserved conhecido; o push
dele pode precisar da permissão `workflows` no token.

## O que o Eai precisa fazer (uma vez)

1. Gerar a keystore num computador confiável (senha forte, guardar bem —
   **perder a chave = nunca mais atualizar por cima**, todo mundo teria
   que desinstalar de novo):

   ```sh
   keytool -genkeypair -v -keystore biohazard7-release.keystore \
     -alias biohazard7 -keyalg RSA -keysize 4096 -validity 10000
   ```

   (ele pede as senhas e os dados do certificado; usa a mesma senha pra
   keystore e chave pra simplificar, ou duas e guarda as duas.)

2. Backup offline em pelo menos 2 lugares (pen drive + nuvem privada,
   por exemplo): arquivo `.keystore` + senhas + alias. **Nunca** commitar
   a chave, nunca colar senha/chave em chat.

3. Gerar o base64 e cadastrar os 4 secrets no GitHub (UI ou `gh`):

   ```sh
   # Linux
   base64 -w0 biohazard7-release.keystore > keystore.b64
   # macOS
   base64 -i biohazard7-release.keystore -o keystore.b64
   gh secret set RE7_KEYSTORE_BASE64 < keystore.b64
   gh secret set RE7_KEYSTORE_PASSWORD   # digita a senha no prompt
   gh secret set RE7_KEY_ALIAS           # ex.: biohazard7
   gh secret set RE7_KEY_PASSWORD
   ```

   Apaga o `keystore.b64` depois de cadastrar.

## Transição: uma última desinstalação

As builds atuais foram assinadas com chave efêmera (cada CI gerava uma).
A primeira build assinada com a chave fixa **não instala por cima** da
atual — assinatura diferente, o Android recusa (e o updater também
recusa, com a mensagem explicando). É uma vez só:

1. Backup antes: saves em `Android/media/ch.plum.re7recomp/saves`,
   dados do jogo/cache em `Android/data/ch.plum.re7recomp/files/`
   (`game/` e `user/`, inclui `user/jit_cache`). Copia pra fora das
   pastas do app.
2. Desinstala a versão antiga e instala a primeira com a chave fixa.
3. Restaura saves/dados pros mesmos lugares, se o Android tiver apagado.
4. Daí em diante: toda atualização instala por cima pelo botão no app,
   mantendo saves, dados e cache — sem desinstalar nunca mais, desde
   que a chave fixa seja sempre a mesma.

## Duas chaves fixas separadas (ordem do Eai, 2026-12-19)

A variante principal e a variante AOT/teste usam **keystores
fixas diferentes**, nunca a mesma:

| Variante | Pacote | Secrets |
|---|---|---|
| Principal | `ch.plum.re7recomp` | `RE7_KEYSTORE_BASE64`, `RE7_KEYSTORE_PASSWORD`, `RE7_KEY_ALIAS`, `RE7_KEY_PASSWORD` |
| AOT/teste | `ch.plum.re7recomp.aot` | `RE7_AOT_KEYSTORE_BASE64`, `RE7_AOT_KEYSTORE_PASSWORD`, `RE7_AOT_KEY_ALIAS`, `RE7_AOT_KEY_PASSWORD` |

O workflow escolhe o conjunto pelo input `variant` (push de tag
= principal) e recusa assinar o pacote principal com a chave
AOT ou o pacote AOT com a chave principal (confere o
`applicationId`). O updater da principal nunca oferece asset
`-aot-` e o da AOT só oferece asset `-aot-`; pacote e
certificado continuam conferidos antes de instalar. Gerar
**duas** keystores separadas, com backups separados — ver
`NOVA_VERSAO_CHAVE_FIXA_REPORT.md`.
