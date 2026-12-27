# DRIVER 3.7.0 TESTE — FristOneRR v3.7.0 como opção (local, NÃO subir sem "sobe")

Data: 2026-12-27. Ordem do Eai: "Coloca a 3.7 então como teste" +
"E corriga o kfail se ele ainda existir nela". Árvore:
`~/workspace/re7-correcoes-10107`, versão da build única **1.0.36-aot.1 /
code 10108** (bump 2026-12-27; nada subiu, nada foi pushado/disparado; ver BUILD_UNICA_REPORT.md). Sem promessa
de FPS: é um A/B para ver se fugir do compilador Kraid compensa
perder o compilador novo.

## O que foi adicionado

- **Binário oficial embutido** no mesmo padrão do v4.0.1/rc17
  (base64 em partes, extraído na primeira seleção, sha256 da lib
  conferido na extração, licença extraída ao lado da lib):
  `android/app/src/main/assets/panvk_frist370.adpkg.zip.b64.part01..05`
  (cada parte < 2 MiB). Fonte: release oficial
  FristOneRR/FristOneRR-Panvk-Driver tag `v3.7.0`, arquivo
  `PanVK-FristOneRR-V.3.7.0.zip`.
- **SHA256 conferido ANTES de embutir: SIM.**
  Zip baixado = `6e9129a3b9db5204c315df2ba5836fb88dea063686a0d11426de992e9e2409c5`
  (idêntico ao publicado nas notas da release e ao digest da API do
  GitHub); lib interna `libvulkan_panfrost.so` (24.195.096 bytes) =
  `e6e92930cc70f3fae6d7157c5de71598f27b4b1fdfce89504f6c8b6aeda12801`
  (também o publicado). As partes embutidas decodificam de volta
  para o mesmo zip (provado por `tools/test_driver370.py`).
  `meta.json`: nome `PanVK-FristOneRR-V.3.7.0`, Mesa 27,
  `minApi 28`, `libraryName libvulkan_panfrost.so`; o zip traz
  `LICENSE-Mesa.txt` (MIT), extraído junto da lib como nos outros.
- **Opção selecionável de verdade**: modo
  `bundled:fristonerr-v3.7.0-test` em `VulkanDriverManager.java`
  (spec + `ensureBundledFrist370`), entrada no seletor
  `cycleDriver()` do `Launcher.java` logo depois do v4.0.1, rótulo
  novo `drv_frist370` nos 5 idiomas — pt-BR: **"PanVK FristOneRR
  v3.7.0 (TESTE, sem compilador Kraid)"** — legenda do driver
  atualizada nos 5, pill do hero mostra "PanVK FristOneRR v3.7.0
  teste" (e a do v4.0.1 passou a dizer "v4.0.1" para não confundir).
  612 chaves idênticas nos 5 locales (608 + 4 da build única).
- **Padrão intocado**: Auto continua DXVK 3.2.1 + FristOneRR
  v4.0.1 no Mali, fallback faux123 rc17 (+ 2.6.9). Nenhum driver
  nem DXVK foi removido. O 3.7.0 nunca entra no Auto nem como
  fallback de ninguém; só roda se for selecionado na mão.
  Selecionar ele marca o perfil como Custom (igual a selecionar o
  v4.0.1 na mão) — é honesto, não é o preset.
- **Fallback limpo**: se a extração do 3.7.0 falhar, cai para o
  rc17 **logado**, nunca silenciosamente para o v4.0.1 (um teste
  quebrado não pode virar uma sessão do padrão disfarçada). Se o
  3.7.0 extrair mas falhar ao carregar/probar no nativo, o fallback
  oferecido também é o rc17, e o log diz o driver efetivo.
- **Gate de CI** (`.github/workflows/build-lazy-apk.yml`): presença
  das 5 partes + tamanho decodificado exato (6.259.246) + sha256 do
  zip decodificado igual ao oficial, igual ao gate do v4.0.1.
- **Licença**: seção nova em `THIRD_PARTY_NOTICES.md` (MIT, hashes,
  uso como teste explícito).
- **Check novo**: `tools/test_driver370.py` (host, sem javac):
  pacote/hashes/meta/licença, ausência de Kraid no binário,
  seletor/rótulos/paridade de chaves, padrão 3.2.1+v4.0.1 intacto,
  versão intacta. **ALL OK.**

## kfail470 no 3.7.0 — conclusão: não existe nele (evidência)

O kfail470 é um panic **do compilador Kraid** (log do 6.0.3:
fragment shader com attachment `VK_FORMAT_B10G11R11_UFLOAT_PACK32`,
"Kraid off for this process"). Evidência de que o 3.7.0 não tem
esse caminho:

1. Notas oficiais: o Kraid foi introduzido no **v4.0.0** ("New
   shader compiler: Kraid"); o v3.7.0 é anterior e usa o
   compilador antigo do Panfrost/Bifrost.
2. Binário: o `libvulkan_panfrost.so` do 3.7.0 tem **zero**
   ocorrências de "kraid"/"kfail" nas strings; o do v4.0.1
   embutido tem 84 de "kraid", incluindo literalmente
   `kfail470: NIR value ...` e `kfail470 Kraid failed on
   compile ...`. O panic é código do Kraid — sem Kraid, sem
   kfail470.
3. Correção do nosso lado, mesmo assim ativa: o nome do driver
   efetivo contém "FristOneRR", então o guarda que já existe em
   `android/native/android_main.c` continua ligando o
   remapeamento `R11G11B10 -> RGBA16F`
   (`HP_R11G11B10_RGBA16F=1`) no Mali com DXVK
   3.2.1/3.1.1/3.2.0/3.1.0 — o formato empacotado que disparava o
   panic nem chega ao compilador, nos dois drivers. Isso mantém o
   A/B justo (mesmo custo de banda do RGBA16F nos dois lados) e
   cobre qualquer resíduo da classe no compilador antigo. Nos
   backends sem o remapeamento portado (2.7.1/2.7.0/2.6.2/legacy/
   panDXVK) o log de aviso continua saindo, mas sem Kraid a classe
   de panic não existe; o teste recomendado é com o DXVK 3.2.1
   padrão mesmo.
4. Nada foi inventado dentro do binário fechado. O que **não** está
   provado: que o 3.7.0 abra e desenhe neste jogo/celular (builds
   antigos do FristOneRR já não funcionaram no celular do Eai; o
   3.7.0 é testado pelo autor no Mali-G57 MC2, mas não aqui) e
   nenhum número de FPS. Só o teste no celular decide.

## Encaixe (wrapper, carga, cache)

- **Wrapper 3.1.0**: exigência do autor é para o **Winlator**
  (DXVK 2.7+/3.x dentro do container). Este app não usa wrapper:
  carrega o driver direto pelo caminho próprio (driver customizado
  estilo adrenotools, `RE2_VK_DRIVER=custom` + dir/lib/nome), o
  mesmo caminho que v4.0.1 e rc17 já usam aqui. Nada de wrapper foi
  reintroduzido. `minApi 28` e `libvulkan_panfrost.so` batem com o
  padrão dos outros dois; alvo Valhall G57 nas notas do autor.
  CSF (G610+) não é suportado pelo 3.7.0 — irrelevante no G57, e a
  seleção é manual.
- **Cache Mesa/driver: separado.** Com o 3.7.0 selecionado, o
  `RE2_MESA_CACHE_DIR` aponta para `mesa_cache_frist370` (novo),
  então binário compilado pelo compilador antigo nunca mistura com
  binário do Kraid. O botão "Limpar cache Mesa/Driver" do launcher
  limpa os dois. Primeira abertura no 3.7.0 compila do zero nesse
  cache — engasgo de compilação na primeira sessão é esperado e
  **não** é o número para comparar; compare da segunda abertura em
  diante (ou depois de passar pela área).
  Ressalva do revisor corrigida (2026-12-27): se o 3.7.0 extrair
  mas falhar ao carregar no nativo, `vk_driver.cpp`
  (`fixMesaCacheForEffectiveDriver`, logo após gravar
  `RE2_VK_EFFECTIVE_NAME` e nos caminhos terminais de System)
  troca `MESA_SHADER_CACHE_DIR`/`XDG_CACHE_HOME`/
  `RE2_MESA_CACHE_DIR` de `mesa_cache_frist370` para a pasta irmã
  `mesa_cache` quando o driver efetivo não contém "v3.7.0" —
  antes da criação do device DXVK — para a sessão de fallback
  (rc17/System/Auto) não escrever binário de outro driver na
  pasta do teste.
- **Cache DXVK: compartilhado por backend** (`dxvk321_cache` etc.),
  como já era entre v4.0.1/rc17/importado: o state cache é
  independente de driver e o pipeline cache é validado pelo UUID
  do driver. As notas do autor pedem limpar o cache de shader ao
  trocar de driver no Winlator; aqui o cache do compilador já é
  separado, então limpar o DXVK não é necessário — e limpar
  destruiria o warmup/hot-first da comparação. Se algo estranho
  aparecer (gráfico faltando), aí sim: "Limpar cache DXVK/Pipeline"
  no launcher e abrir de novo, sabendo que recompila.

## Como ativar no celular (quando a build subir)

1. Abrir o app, aba **Driver e controles**.
2. Tocar no botão **"Driver Vulkan: ..."** até aparecer
   **"Driver Vulkan: PanVK FristOneRR v3.7.0 (TESTE, sem compilador
   Kraid)"** (a partir do Auto são 8 toques; ele vem logo depois do
   v4.0.1).
3. Manter o DXVK em **3.2.1** (o padrão) para comparar com o
   padrão de verdade.
4. Fechar e abrir o jogo (troca de driver vale na próxima
   abertura). Para voltar: tocar até **Auto** (volta v4.0.1) — o
   cache do 3.7.0 fica guardado separado, não atrapalha.

## O que observar no teste

- **Abriu com imagem?** (FPS/presents sem imagem não conta.)
- **Log**: `[driver] effective driver selection: PanVK FristOneRR
  v3.7.0 (teste, sem Kraid, bundled) (explicit TEST, pre-Kraid;
  ...)` e o nome efetivo no boot do DXVK; **nenhuma** linha
  `kfail470`/`Kraid` (não há Kraid para falhar — se aparecer, é
  sinal de que não era o 3.7.0 rodando). Linha do remapeamento:
  `R11G11B10->RGBA16F remap=1`.
- **Trecho pesado, mesmo lugar/save**: fps/ms mediano vs v4.0.1,
  da segunda abertura em diante (cache do 3.7.0 já quente).
  Perder o Kraid pode custar FPS (o autor mediu ganho do Kraid em
  outro jogo) ou o panic sumir pode valer mais — sem promessa,
  o número do celular decide.
- Gráfico errado/preto, crash na carga ou queda para rc17 no log =
  o 3.7.0 não encaixou aqui; voltar para Auto e mandar o log.

## Hard rules / testes

ResizeBuffers/resolução/swapchain/`re7.exe` intocados; 5 flags de
tela preta OFF intocadas; `samplerLodBias=0.00`/
`useEarlyDiscard=False` intocados; cache `re2jit-v8` intocado;
TSO opt-in default OFF intocado; cheats `writes=off` intocado;
frame generation continua ausente; nenhum link/nome de fonte do
jogo. Arquivos tocados: 5 assets novos,
`VulkanDriverManager.java`, `Launcher.java`, `Re7Activity.java`,
strings nos 5 locales, `.github/workflows/build-lazy-apk.yml`,
`THIRD_PARTY_NOTICES.md`, `tools/test_driver370.py` (novo), este
relatório.

Testes de host rodados: `tools/test_driver370.py` ALL OK;
`cargo test --lib` em `jit/`: 49 passed; harnesses C (ASan/UBSan)
`test_audit_10107` (W64_LOWMEM=1), `test_boundary`,
`test_superlog`, `test_lock_core`, `test_event_fast`,
`test_cheats_mods`: PASS; `test_fetch_driver_pkg.py`: 12/12; XML
dos 5 locales válido, 612 chaves idênticas; YAML do workflow
válido. Não compilou no host (pré-existente): Java/Android (sem
javac/SDK) — prova de build é o CI quando o Eai mandar subir.
`audit_clean_tree.py` não roda nesta árvore (cópia sem `.git`,
pré-existente); as partes novas respeitam o limite de 2 MiB.
