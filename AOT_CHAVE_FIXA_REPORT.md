# AOT 1.0.19-aot.1/code 10091 — chave fixa AOT + auto-update + shader warmup

Preparado **local** na branch `exp/aot-compilar-tudo`
(worktree `~/workspace/re7-aot-separada`), portando o diff completo
da principal 1.0.19/code 91 (`exp/chave-fixa-shader-warmup`, sobre
`7306df0`) sobre a variante AOT 1.0.18-aot.1/code 10090.
**Nada foi subido**: sem push, sem dispatch de CI, principal
intocada. Sobe só a variante de teste AOT, depois da revisão do
agente 2 e do "sobe" do Eai. Nenhum secret/senha/keystore foi
lido, impresso ou commitado.

## Identidade (mantida)
- Pacote `ch.plum.re7recomp.aot` (`applicationIdSuffix = ".aot"`),
  nome **Biohazard 7 AOT** nos 5 idiomas, instala ao lado da
  principal com dados totalmente separados.
- Bump novo e único: **1.0.19-aot.1/code 10091** (88/89/90/91 da
  principal e 10090 da AOT anterior não reusados).
- Compilar tudo + esperar na primeira abertura: semeadura
  `BuildConfig.AOT_VARIANT` intacta (escolha salva sempre vence).
- Visual amarelo slim, fundo slim, só música e as 42
  configurações mantidos (+1 toggle novo, o do shader warmup,
  igual à principal).

## O que entrou (porte da 1.0.19)
- `AppUpdater.java` + botão Verificar atualização: a AOT só
  oferece asset `project-biohazard-aot-v...`, nunca o da
  principal (e vice-versa); pacote, versionCode e certificado
  conferidos antes de instalar; download só no toque.
- `ShaderWarmup.java` + toggle em Performance (padrão ligado):
  inventário + backup atômico + restore dos caches DXVK
  gravados. **Sem promessa de FPS** — área/combinação nova ainda
  compila na primeira vez; confirmar no celular.
- Defesa tela-atrás da principal (páginas nascem GONE, painel
  reafirmado GONE): **causa não provada**, é defesa em
  profundidade; se continuar no celular, precisa de print/vídeo.
- `REQUEST_INSTALL_PACKAGES`, log nativo `[shader-warmup]`,
  strings ×5 (34 novas por idioma), relatórios
  `AUTO_UPDATE_REPORT.md`/`NOVA_VERSAO_CHAVE_FIXA_REPORT.md`
  (referenciados pelo workflow/build).

## Adaptações específicas da variante (além do porte)
1. **Nome do asset**: `tools/build.sh` agora gera
   `project-biohazard-aot-v1.0.19-aot.1-b10091-<hash>.apk`
   também no modo `--lazy` quando o pacote é `.aot` (antes só no
   modo host-AOT; sem isso o updater de nenhuma variante
   ofereceria o APK). Era o requisito já sinalizado no relatório
   da principal.
2. **Regex do updater**: aceita o sufixo `-aot.<n>` do
   versionName entre versão e `-bCODE`
   (`-v1.0.19-aot.1-b10091`); asset da principal continua
   casando. Vale sincronizar na principal depois.
3. **Workflow desta branch**: input `variant` com default
   **`aot`** e fallback de tag push também `aot` — seleciona os
   secrets `RE7_AOT_KEYSTORE_*`/`RE7_AOT_KEY_*`, nunca os da
   principal. Escolher `main` explicitamente é recusado pela
   trava de pacote (`.aot` ≠ chave principal). O diff toca
   `.github/workflows/build-lazy-apk.yml`: o push pode bater no
   **403 conhecido** de permissão `workflows` — é permissão, não
   erro do código.

## Regras duras (intactas; diff não toca nenhuma)
5 flags tela-preta OFF (`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`,
`HP_NEON_COPY`, `HP_DIRCACHE`, `HP_IO_CACHE`), cache
`re2jit-v8`, `samplerLodBias=0.00`, `useEarlyDiscard=False`,
padrão DXVK 3.2.1 + FristOneRR v4.0.1 com fallback 2.6.9 +
faux123 rc17, nenhum DXVK/driver removido, sem tocar
ResizeBuffers/resolução/swapchain/`re7.exe`, sem link/fonte do
jogo.

## Validações locais
- `python3 tools/audit_clean_tree.py` → **AUDIT PASS (329 files)**.
- `git diff --check` limpo; `sh -n build.sh tools/build.sh` ok.
- XML: manifest + 5 `strings.xml` parseiam; paridade total
  (544 chaves/idioma, sem duplicadas, formatadores iguais);
  `app_name` = "Biohazard 7 AOT" nos cinco. Workflow YAML
  parseia. Referências `R.string` resolvem.
- `tools/test_fetch_driver_pkg.py` → 12/12 PASS.
- Simulação da trava variant/pacote com o `build.gradle.kts`
  real: `variant=aot` aceito (secrets `RE7_AOT_*`),
  `variant=main` recusado. Simulação do filtro de asset do
  updater: AOT↔asset AOT oferece (1.0.19/10091); cruzamentos
  AOT↔principal nunca oferecem.
- **Sem JDK/NDK local**: Java/C não compilaram aqui; prova é o
  CI depois do "sobe" + teste no celular.

## Ressalvas pro Eai
- **Primeira instalação com chave fixa AOT exige desinstalar a
  AOT antiga** (chave efêmera não instala por cima). Antes:
  backup dos saves em `Android/media/ch.plum.re7recomp.aot/saves`
  (e dados em `Android/data/ch.plum.re7recomp.aot/files/`) pra
  fora das pastas do app. A principal não é afetada.
- Dados da AOT continuam separados da principal: reimportar
  ~15 GB ou copiar manualmente (não testado); configurações
  zeradas; espaço duplicado. Teto frio de compilação ~15–19 min
  sem boost (ver `AOT_SEPARADA_REPORT.md`).
- Update in-app só chega de release pública do
  `Biohazard-7-Android` com asset `-aot-`; artifact do Actions
  não chega pelo app.
- Tela-atrás e shader warmup sem prova em celular ainda; um
  teste essencial por vez, com log.
