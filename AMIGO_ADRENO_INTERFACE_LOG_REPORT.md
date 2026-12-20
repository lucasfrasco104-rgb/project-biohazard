# Amigo Adreno (SM-S936B) — interface, driver Auto 8xx e exportar log

Correções preparadas e revisadas localmente; aplicadas isoladas sobre o
remoto `24d837b` (1.0.26-aot.1/code10098) para a build
1.0.27-aot.1/code10099 na branch `exp/aot-compilar-tudo`, com o “pode
subir” do Eai em 2026-12-20.

## Causas (provado vs hipótese)

1. **Interface quebrada — PROVADO no código.** O card CONFIGURAÇÃO
   ATIVA (`settingsSummaryBody`, sem `maxLines`) ficava no
   `LinearLayout main` acima do `pageHost` (weight 1): o corpo de
   ~11 linhas (5 grupos de `ActiveConfigSummary` com quebra) comia
   ~55% da altura e esmagava as páginas de opções numa faixinha.
   Fundo `COL_CARD_GLASS` (alpha 0xE0) + gradiente do painel caindo
   até alpha 45 à direita deixavam o texto da tela inicial vazar.
2. **Jogo preto com contador de FPS — PROVADO o caminho, hipótese
   forte a consequência.** `isTurnipAutoGpu()` só auto-selecionava
   Turnip em Adreno 6xx e 7xx com Vulkan <1.3; Adreno 8xx em Auto
   caía no Vulkan do **sistema**. Com prefs resetadas no AOT, Auto =
   System — justamente a combinação NÃO provada no SM-S936B dele; a
   provada (84,7 min, v1.0.1/code73) é Turnip Gen8 V39 + DXVK 3.2.1.
   Que System+DXVK 3.2.1 nesse aparelho desenha preto com HUD é a
   hipótese que explica o vídeo; só o teste no celular confirma.
3. **Exportar log "não acontece nada" — PROVADO no código.**
   `exportRuntimeLog()` só abria o picker `ACTION_CREATE_DOCUMENT`
   e todo feedback ia para `status`, que fica na tela principal
   **atrás** do painel de configurações. Picker falhando/cancelado =
   silêncio literal. `createDiagnosticPackage()` idem dependia de
   `status` (sucesso tinha dialog; "gerando" e erro, não).

## Correções

### A. Interface (Launcher.java)
- Card compacto por padrão: corpo `maxLines=2` + ellipsize END
  (linhas ~5695-5712); toque no card expande (teto `maxLines=6`) /
  recolhe, com chevron ▾/▴ e dica na string
  `settings_summary_note` (5 locales). Resumo ao vivo mantido
  (`updateActiveConfigSummary()` intocado), nenhuma opção removida.
- Fundo do card opaco: `COL_CARD_GLASS` → `COL_PANEL_ALT` (0xFF...).
- Gradiente do painel quase opaco em toda a largura
  (255/255/252/244, era 248/240/120/45; ~linha 5456): texto de trás
  não vaza mais na área de conteúdo. Trade-off assumido: a arte da
  casa atrás do painel praticamente some — legibilidade primeiro.
- `pageHost` (weight 1) recupera a maior parte da altura.

### B. Driver Auto Adreno 8xx (vk_driver.cpp + novo header)
- Novo `android/native/vk_gpu_classify.h` (puro, sem Android/Vulkan):
  `adrenoGeneration()` (aceita "Adreno830v2", "Adreno (TM) 830";
  vendor conhecido não-Qualcomm nunca classifica; vendor
  desconhecido classifica pelo nome, como antes via kgsl),
  `isAdreno8xx()`, `isLegacyTurnipAutoGpu()` (regra 6xx/7xx<1.3
  idêntica à anterior).
- `vk_driver.cpp`: cadeia Gen8 extraída para `pushTurnipGen8Chain()`
  (~linha 591), reusada por `turnipgen8` explícito, pelo fallback
  Auto dos slots Qualcomm import-only e pelo **Auto em Adreno 8xx**
  (~linha 832): Gen8 V39 embutido > v27 > v26 > System (System só
  se nenhum Turnip embutido carregar/probar; log explicita a
  escolha). Adreno 6xx/7xx e Mali (FristOneRR > rc17 > System)
  inalterados; `system` explícito continua system.
- Comentários do topo de `vk_driver.cpp` e de
  `VulkanDriverManager.java` atualizados; rótulos `drv_auto` e
  `drv_auto_bundled` reescritos nos 5 locales dizendo a verdade:
  Gen8 em Adreno 8xx, Turnip em 6xx/7xx<Vk1.3, PanVK FristOneRR
  embutido em Mali.
- Teste host novo `tools/test_vk_gpu_classify.cpp` (15 casos).

### C. Exportar log com sinal de vida (Launcher.java)
- `exportRuntimeLog()` (~linha 3847): Toast imediato "Exportando o
  log…", grava direto em thread em `diagnosticsDir(this)`
  (`Android/media/<pkg>/diagnostics/re7-log-<ts>.txt`, mesmo lugar
  do diag zip), sucesso = Toast + AlertDialog com nome/caminho/
  tamanho + botão copiar caminho (padrão do diag zip, via novo
  `showSavedFileDialog()` ~linha 3916). Guarda anti-reentrada com
  Toast. Só se a gravação direta falhar: Toast do erro + fallback
  para o picker atual (`exportRuntimeLogViaPicker()`).
- Picker: falha ao abrir = Toast + dialog; cancelamento no
  `onActivityResult` = Toast "cancelada, nenhum arquivo salvo"
  (antes retorno silencioso); sucesso/erro do picker = Toast
  (+dialog no erro). `EXPORT_LOG` existente preservado.
- `createDiagnosticPackage()` (~linha 4297): Toast imediato de
  "gerando…" (inclusive se já estiver rodando), sucesso Toast +
  dialog (mesmo `showSavedFileDialog`), erro Toast + dialog.
  Nunca mais só `status`.
- Strings novas nos 5 locales: `log_export_working`,
  `log_export_title`, `log_export_message`, `log_export_path_copied`,
  `log_export_cancelled` (paridade e format specifiers conferidos
  por script: 552 chaves/locale, 0 faltando, 0 mismatch).

### D. Não tocado
ResizeBuffers/resolução/swapchain/re7.exe, `samplerLodBias=0.00`,
`useEarlyDiscard=False`, as 5 flags de tela preta, cache
`re2jit-v8`, default DXVK 3.2.1+FristOneRR no Mali, nenhuma opção
removida, nenhum bump de versão.

## O que já estava sujo antes (registrado antes de editar)

`git status --short` prévio:
```
 M .github/workflows/build-lazy-apk.yml
 M CATALOGO_MESTRE_REPORT.md
 M android/app/build.gradle.kts
 M android/app/src/main/java/ch/plum/re7recomp/Launcher.java
 M android/app/src/main/java/ch/plum/re7recomp/MaliPreset.java
 M android/app/src/main/java/ch/plum/re7recomp/Re7Activity.java
 M android/app/src/main/res/values-de/strings.xml
 M android/app/src/main/res/values-es/strings.xml
 M android/app/src/main/res/values-pt-rBR/strings.xml
 M android/app/src/main/res/values-zh-rCN/strings.xml
 M android/app/src/main/res/values/strings.xml
 M android/native/android_main.c
 M gfx/dxvk/prepare_321.py
 M gfx/hp_d3d11.cpp
 M jit/src/arena.rs
 M jit/src/lib.rs
 M runtime/src/core.c
 M runtime/src/hp_wave6.h
 M runtime/src/wasapi.c
 M runtime/src/xaudio2.c
 M tools/TestMaliPreset.java
 M tools/make_hotfirst_master.py
 M tools/test_make_hotfirst_master.py
 M tools/test_wave6.c
?? FPS_COUNTER_FIX_REPORT.md
?? GUEST_SAMPLER_UAV_REPORT.md
?? MEDIDOR_AUDIO_PRESET_REPORT.md
?? runtime/src/hp_guest_sample.c
?? runtime/src/hp_guest_sample.h
?? runtime/src/hp_present_count.h
?? tools/test_guest_sample.c
?? tools/test_present_count.c
?? tools/test_uav_warn_once.py
```

`git diff --stat` prévio:
```
 .github/workflows/build-lazy-apk.yml               |  27 +++--
 CATALOGO_MESTRE_REPORT.md                          |  15 ++-
 android/app/build.gradle.kts                       |   4 +-
 .../src/main/java/ch/plum/re7recomp/Launcher.java  |  55 +++++++++-
 .../main/java/ch/plum/re7recomp/MaliPreset.java    |  25 +++++
 .../main/java/ch/plum/re7recomp/Re7Activity.java   |   5 +
 android/app/src/main/res/values-de/strings.xml     |   3 +
 android/app/src/main/res/values-es/strings.xml     |   3 +
 android/app/src/main/res/values-pt-rBR/strings.xml |   3 +
 android/app/src/main/res/values-zh-rCN/strings.xml |   3 +
 android/app/src/main/res/values/strings.xml        |   3 +
 android/native/android_main.c                      | 112 ++++++++++++---------
 gfx/dxvk/prepare_321.py                            |  60 +++++++++++
 gfx/hp_d3d11.cpp                                   |  55 ++++++++--
 jit/src/arena.rs                                   |  31 ++++++
 jit/src/lib.rs                                     |  16 +++
 runtime/src/core.c                                 |  66 +++++++++++-
 runtime/src/hp_wave6.h                             |  58 +++++++++++
 runtime/src/wasapi.c                               |   4 +-
 runtime/src/xaudio2.c                              |   4 +-
 tools/TestMaliPreset.java                          |  18 ++++
 tools/make_hotfirst_master.py                      |  37 +++++--
 tools/test_make_hotfirst_master.py                 |   8 +-
 tools/test_wave6.c                                 |  72 +++++++++++++
 24 files changed, 593 insertions(+), 94 deletions(-)
```

Arquivos que ESTA tarefa tocou: `Launcher.java`, `vk_driver.cpp`,
`VulkanDriverManager.java` (estava limpo), os 5 `strings.xml`
(já sujos de antes), novos `android/native/vk_gpu_classify.h`,
`tools/test_vk_gpu_classify.cpp` e este relatório. Todo o resto da
sujeira anterior foi preservado como estava.

## Testes rodados (resultado real)

- `g++ -std=c++17 -Wall -Wextra tools/test_vk_gpu_classify.cpp` +
  execução: **PASS, 15/15** (Adreno830v2 e "Adreno (TM) 830" = 8xx;
  gate de vendor Mali; 6xx sempre; 7xx só <1.3; Mali/unknown não
  classificam).
- `g++ -fsyntax-only` em `vk_driver.cpp` com stub de
  `android/log.h` (sem `RE2_ADRENOTOOLS`): **PASS** — mas isso NÃO
  compila o corpo guardado (adrenotools/Vulkan), que só a CI prova.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (351 files
  clean)**.
- XML dos 5 locales parseado + paridade de chaves/formatos: **PASS**.
- Testes host Java (`tools/Test*.java`, incl.
  `TestActiveConfigSummary`/`TestDiagnosticPackage` relevantes):
  **NÃO rodados — não há JDK nesta máquina** (`javac` ausente, sem
  `/usr/lib/jvm`). Nenhuma dessas classes puras foi alterada, mas o
  PASS delas não foi verificado aqui.
- **Android NÃO compilado** (sem SDK/NDK local): não afirmo que
  compila; prova é a CI numa build futura autorizada pelo dono.

## Teste único no celular do amigo (depois de build futura)

Uma sessão só, nesta ordem, sem mudar mais nada: (1) abrir
Configurações e confirmar card compacto (2 linhas), toque expande/
recolhe, opções ocupando a maior parte da tela e sem texto vazando
atrás; (2) deixar Driver Vulkan em **Auto** (não selecionar Gen8 na
mão — é o Auto que está em teste), preset/DXVK como no vídeo, abrir
o jogo e confirmar imagem (não só contador) por alguns minutos;
(3) voltar e tocar Exportar log: tem que aparecer Toast + dialog
com caminho, e o arquivo existir em
`Android/media/<pkg>/diagnostics/`; mandar esse log (ele mostra a
linha "Auto on Adreno 8xx ... Turnip Gen8 V39"). Sem promessa de
FPS: o que se prova é imagem + interface + log.

## Ressalvas do revisor aplicadas

Programador, local apenas (sem commit/push/upload/bump), por cima da
mesma árvore suja. O teto de 6 linhas do card expandido NÃO foi
mexido (aceito pelo revisor). Nenhuma string nova criada — os
rótulos reusam `drv_auto_bundled` e textos curtos da pill, então os
5 locales não precisaram de edição.

1. **Rótulos Auto que assumiam Mali** (`Launcher.java`):
   - Novo `adrenoGeneration()` (~linhas 481-508): lê
     `/sys/class/kgsl/kgsl-3d0/gpu_model` via `readSmallFile()`
     existente (mesmo padrão de `appendDiagnosticHeader`), parse
     espelhando `adrenoGeneration()` de `vk_gpu_classify.h`
     (≥2 dígitos após "adreno"), resultado em cache estático
     (`cachedAdrenoGen`). Retorna a geração (6/7/8...), 1 se o nó
     kgsl existe mas o modelo não parseia, 0 em Mali/unknown.
   - `driverLabel()` (~linha 543): em Auto + Adreno retorna
     `drv_auto_bundled` (texto já verdadeiro: Gen8 em 8xx, Turnip
     em 6xx/7xx<Vk1.3, FristOneRR em Mali) em vez de
     `drv_auto_custom` "Auto (Mali/PanVK: %1$s)" — o nativo ignora
     importado em Auto no Adreno. Mali/unknown: comportamento
     anterior intacto.
   - Hero pill (~linhas 1169-1171), só em `mode=="auto"` + Adreno,
     antes dos ramos de importado/PanVK: 8xx = "Turnip Gen8 V39",
     6xx = "Turnip", demais gerações = "Auto" (7xx depende da
     versão Vulkan do sistema, que o Launcher não conhece — "Auto"
     é o rótulo honesto). Seleção explícita/custom inalterada;
     Mali/unknown inalterado (segue "PanVK FristOneRR" sem
     importado).
2. **`vk_driver.cpp` ramo Auto 8xx** (~linha 835): agora exige
   `std::strcmp(mode, "auto") == 0 && isAdreno8xxGpu(...)`
   explicitamente. (O fallback dos slots Qualcomm import-only, que
   já é um fallback-para-Auto declarado, não foi mexido.)
3. **`vk_driver.cpp` comentário do bloco turnip27** (~linhas
   770-775): removido o velho "Auto on Adreno stays on v26
   (proven)"; agora diz a verdade atual — Auto nunca escolhe v27
   primeiro: 8xx vai para a cadeia Gen8 V39 (v27 só como fallback
   dela), 6xx/7xx legado ficam no v26, 7xx com Vulkan ≥1.3 fica no
   System.
4. **Export log** (`Launcher.java` ~linhas 3893, 3917-3920):
   `File out` hoisted para fora do `try`; no `catch`, antes do
   `ui.post` que chama o fallback picker, o arquivo parcial da
   gravação direta é apagado (`out.delete()` se existir), para não
   deixar log truncado em `diagnostics/`.

Testes desta rodada (resultado real):
- `g++ -std=c++17 -Wall -Wextra tools/test_vk_gpu_classify.cpp` +
  execução: **ALL PASS, 15/15**.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (352 files
  clean)**.
- Paridade de strings dos 5 locales (XML parseado, chaves +
  format specifiers): **PASS** — 552 chaves/locale, 0 faltando,
  0 extras, 0 mismatch de formato.
- Android/Java NÃO compilado localmente (sem SDK/JDK nesta
  máquina, como já registrado acima): a prova de compilação segue
  sendo a CI numa build futura autorizada pelo dono.

## Verificação final isolada (1.0.27-aot.1/code10099)

Aplicado somente este conjunto sobre `24d837b`, sem a sujeira local de
outras frentes: `python3 tools/audit_clean_tree.py` **AUDIT PASS (350
files clean)**; `tools/test_vk_gpu_classify.cpp` **ALL PASS, 15/15**;
paridade dos 5 locales **PASS** (552 chaves/locale). Android/Java segue
para prova na CI.
