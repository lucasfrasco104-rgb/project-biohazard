# Resumo ao vivo da configuração ativa + legenda prática das opções

Item 2 da fila local (2026-12-16). **Local only — NÃO subir.** Branch
`exp/resumo-config-ativa`, worktree `~/workspace/re7-resumo-config`,
base `def32f2` (0.5.15-exp/56). Versão NÃO bumpada de propósito:
bump é na integração/build, nunca reusar 54/55/56.

## O que foi feito

### 1. Card "CONFIGURAÇÃO ATIVA" ao vivo (topo das Configurações)
- Card novo na coluna principal da folha de configurações, logo abaixo
  do header e acima das páginas das abas — visível em qualquer aba.
- Mostra a configuração inteira em 5 linhas agrupadas (26 opções —
  todas as opções com legenda; correção do bloqueante da revisão,
  que apontou 6 faltando):
  1. Gráficos · Resolução · Aspecto · Interlaced · Frame Rate
  2. DXVK · Async Shaders · Driver Vulkan · VRAM · Frame Queue · TBDR Safe
  3. CPU Cores · Shader Threads · Thermal Adaptive · Adreno Turbo ·
     Log de telemetria · GPU Prof
  4. JIT Compat · JIT Precompile · Precompile Everything ·
     Wait for Full Precompile · Correção do índice de resolução · FPS HUD
  5. Touch Controls · Rumble · Idioma
- **Ao vivo de verdade:** o corpo do card é montado a partir do texto
  atual dos próprios botões de opção (já localizados, "Rótulo: valor"),
  dentro de `updateSettingButtons()` — que é o funil de TODOS os
  listeners de opção, do preset Mali, do perfil do dock, do ciclo de
  driver e do "jogar agora / esperar compilar". Tocou numa opção, o
  resumo muda na hora, e nunca diverge do que as linhas abaixo mostram
  (não há segunda derivação de rótulo a partir das prefs).
- Só exibição: não lê nem escreve nenhuma preferência nova.
- Formatação isolada em `ActiveConfigSummary.java` (Java puro, sem
  Android): junta com " · ", uma linha por grupo, descarta
  null/vazio sem deixar buraco.

### 2. Legenda prática embaixo de cada opção
- 26 opções (abas Gráficos, Performance, Driver & Controles) + o botão
  Importar driver Vulkan ganharam uma legenda curta em linguagem
  simples: o que faz + o custo/troca. A do importar driver avisa que
  ele já é selecionado ao importar, que no Mali o validado é o PanVK
  e que driver errado pode impedir o jogo de abrir.
  Ex.: Resolução — "Menor é mais leve pra GPU e costuma ficar mais
  liso; maior deixa a imagem mais nítida"; VRAM — "1800 MB é o teto
  validado no Mali; maior pode gerar pressão"; Precompile Everything —
  "Com o cache pronto instalado, geralmente é desnecessário".
- Sem promessa de FPS em nenhuma legenda.
- Legenda é `TextView` passivo (sem clique, sem listener, sem pref);
  o botão mantém listener e valor armazenado originais. Botões de ação
  (Dados/Cache, Ferramentas, remover driver) não ganharam legenda —
  são ações, não opções; importar driver é a exceção pedida na revisão.
- Correção junto: a alternância de cor das linhas agora conta botões,
  não filhos da página (as legendas são filhas e virariam a paridade).

### 3. Strings nos 5 locales
- 29 chaves novas (título + nota do card + 27 legendas) em
  `values/`, `values-pt-rBR/`, `values-es/`, `values-de/`,
  `values-zh-rCN/` — 265 → 300 chaves por locale (com o complemento), paridade exata de
  chaves e format specifiers (verificado por script).

## Estilo / música / fundo — intocados
- Card e legendas usam a mesma paleta Figma existente
  (`COL_PANEL`, `COL_PILL_STROKE`, `COL_AMBER`, `COL_TEXT`, `COL_MUTED`,
  raio 10) e os mesmos helpers (`heroBg`). Nenhum botão/lugar novo fora
  da folha de configurações; dock, hero e PLAY iguais.
- `LauncherVideoBackgroundView` e `HeroBackgroundView` não foram
  tocados: fundo continua igual. `LauncherAmbientAudio` só ganhou a
  escala de volume do complemento abaixo; música continua nas
  configurações.

## Regras duras — cumpridas
- Nada de ResizeBuffers/resolução interna/swapchain, nada de patch no
  re7.exe, nenhum código nativo tocado.
- Proteções validadas intactas (VRAM 1800 citado só na legenda;
  `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF, caminho MP4,
  `mali_crash_log.txt` — nenhum tocado).
- Nenhum default mudado; única preferência nova é
  `music_volume_pct` (complemento abaixo). Resumo/legendas são só
  exibição.
- Sem upload/push/build. Versão segue 0.5.15-exp/56 na branch.

## Arquivos
- `android/app/src/main/java/ch/plum/re7recomp/Launcher.java` (card,
  `updateActiveConfigSummary()`, legendas em `addSettingRow`)
- `android/app/src/main/java/ch/plum/re7recomp/ActiveConfigSummary.java` (novo)
- `android/app/src/main/res/values{,-pt-rBR,-es,-de,-zh-rCN}/strings.xml` (+29 cada)
- `tools/TestActiveConfigSummary.java` (novo, teste host)
- `RESUMO_CONFIG_REPORT.md` (este arquivo)

## Testes / auditoria (rodados localmente)
- `tools/TestActiveConfigSummary.java`: **7/7 PASS** (null, vazio,
  entrada única, junção+quebra de linha, null/branco descartados sem
  buraco, trim, config completa em 5 grupos/26 opções incluindo
  turbo/perfLog/gpuProf/jitCompat/resIdxFix/language). Comando no
  cabeçalho do arquivo; JDK local `~/workspace/tools/jdk-25.0.5.1+2`.
- Completude (script): 27 linhas com legenda, 26 entradas no resumo,
  nenhuma opção legendada fora do resumo (importar driver é ação,
  fora por desenho), nenhuma entrada duplicada/sem legenda, e as 6
  do bloqueante presentes.
- Paridade de strings: 294 chaves × 5 locales, mesmos format
  specifiers, XML bem-formado, todo `R.string.*` referenciado existe
  (`cancel`/`ok` são `android.R.string`, pré-existentes).
- `javac` no `Launcher.java` (sem SDK): só erros de símbolo/pacote
  Android ausente — nenhum erro de sintaxe/parse.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (192 files clean)**.

## Não provado / caveats
- **Sem build de CI e sem teste no celular** (fila local, "n suba"):
  compilação Android completa e o visual final só se provam na
  integração. Altura do card em landscape: título+nota numa linha só e
  corpo 11sp pra economizar altura, mas agora são 5 linhas de resumo
  (antes 4, com as 6 opções do bloqueante) e o rótulo longo do driver
  em Auto pode quebrar e empurrar as páginas (que rolam).
  Confirmar no aparelho quando integrar.
- Legendas es/de/zh são tradução direta e curta; pt-BR e en são as
  de referência. Revisão de falante nativo não feita.
- Ganho de FPS: nenhum alegado — é só leitura/legenda.

## Complemento do coordenador (2026-12-16)

- **Painel compacto no hero, antes do launch**: linha acima do
  "Jogar agora / Esperar compilar", mesmo estilo glass da pill de
  status, montada das prefs reais a cada `updateSettingButtons()`:
  preset, VRAM (pref; `auto` = teto nativo), `gplAsyncCache` e
  `minSwapchainLatency` espelhando a regra nativa do Mali em
  `android_main.c` (False no DXVK 2.6.9+Mali; `n/a` nos outros
  backends, nunca inventado), ADPF (sessão APerformanceHint, API 31+)
  e vídeo MP4 via AMediaCodec. Só exibição.
- **Botão de diminuir a música**: `♪ %` na pill de status do hero;
  toque baixa 100→75→50→25→0 (e volta), persistido em
  `music_volume_pct`, escala aplicada aos dois layers em
  `LauncherAmbientAudio.setVolumeScale` sem tocar volume/mudo do
  sistema. Fundo e música em si inalterados.
- +6 strings × 5 locales (300 chaves/locale, paridade mantida).

- **Correção pós-revisão**: painel hero derivava
  `gplAsyncCache`/`minSwapchainLatency` só do DXVK (False sempre no
  2.6.9), divergindo do nativo fora do Mali. Agora deriva do SoC
  (MediaTek=Mali → False/False; Qualcomm=Adreno → regra async/frame
  queue do `android_main.c`; SoC desconhecido ou outro backend →
  `n/a`, nunca inventado).
