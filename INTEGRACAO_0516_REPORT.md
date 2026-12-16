# Integração 0.5.16-exp/code 57 (LOCAL, sem push/build — revisão independente antes)

Branch `exp/integra-fila-0516`, base `def32f2` (0.5.15-exp/56 verde, run 49872780060).
Cherry-picks na ordem, um de cada vez:

1. Perfis de save isolados `17bf933` — limpo.
2. Resumo config ativa + legendas `ca3b182` — conflito Launcher/strings (adições
   no mesmo ponto): união; pill de perfil + painel resumo empilhados no hero;
   `updateSaveProfileUi()` + resumo no mesmo funil.
3. Etiquetas logs `76c9beb` — conflito só nas constantes de pref: união.
4. Pacote diagnóstico zip `5d31d09` — conflitos: declaração de botões fundida
   (logTagsBtn+diagZipBtn), `saveProfilesDir`/`diagnosticsDir` e diálogos
   etiquetas/zip mantidos os dois (fechamentos de método inseridos), guard
   busy mais estrito (saveProfileBusy) mantido + diagZipRunning.
5. Volume música + dock organizado `c0a7b88` — **volume escolhido: botão do
   dock** (♪ %, pesos 600/300/300/300/536). Pill de volume do item 2 removida
   (criação no status pill, trio musicVolumePct()/cycle/update duplicado,
   `setVolumeScale`); fica uma só implementação: pref `music_volume_pct`,
   `musicVolumePct(p)`, `updateHeroMusicButton`, `setUserVolumeScale`.
   Figma bloqueado (limite Starter) — NÃO é igual ao Figma; prévias locais em
   `~/workspace/re7-previas-fila-20261216/`.
6. Tela preta `242dc2d`+`f90a484` — limpo (CALL/RET flag barriers, flush NT,
   cache v7, surface nula não desanexa, guard NPE, FileDelete unlink único).
7. Compilar antes lento `a02d234` — limpo (boost só no esperar, cache pronto
   zero workers).

Extra (pedido 16:59): marca visual "Modified and Enhanced by XHYN_PH" removida
do launcher (única ocorrência em código Android; era o crédito sob o título na
tela simples/fallback, com link). Licença MIT: exige copyright+permissão nas
cópias — mantidos em `LICENSE`, README e notices; nenhuma atribuição legal
removida, só a marca visual.

Bump: 0.5.16-exp/code 57. Sem tocar ResizeBuffers/resolução/swapchain/
SurfaceView/re7.exe; VRAM 1800, gplAsyncCache=False, minSwapchainLatency=False,
ADPF, MP4 AMediaCodec, mali_crash_log.txt intactos (diff conferido).

Testes locais: strings 371 chaves × 5 locales, 0 missing/extra, format
specifiers iguais; harnesses Java (Temurin 25): TestSaveProfiles 88 OK,
TestLogTags 101 OK, TestDiagnosticPackage 43 OK, TestActiveConfigSummary
ALL PASS; `cargo test --offline` jit: 40 passed/0 failed;
`python3 tools/audit_clean_tree.py` AUDIT PASS (204 files); `git diff --check`
limpo. Sem SDK Android local: compilação do APK é prova da CI após revisão.
Ganho de FPS/tela preta NÃO provados até teste no celular.
