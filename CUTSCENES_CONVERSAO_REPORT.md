# Cutscenes: captura + conversão local automática (preparado local, sem push)

Data: 2026-12-19. Branch `exp/visual-amarelo-slim` sobre `a4263ae`
(1.0.16/code 88, sem bump). Nada commitado/pushado; revisão de outro
agente pendente antes de qualquer upload (regra dos dois agentes).

## Problema (provado pelo log do amigo, Snapdragon 8 Elite, v1.0.1)

Vídeo cinza = faltam os MP4 convertidos. O jogo entrega a cutscene
como stream ASF/WMV anônimo (extraído do `.pak`) ao shim Media
Foundation (`runtime/src/re2_compat.c`): hash FNV-1a64 dos primeiros
64 KiB identifica o stream, procura `user/videos_mp4/<hash16>.mp4`
(ou `<size>.mp4`); miss = 16 frames pretos (shim) + linha em
`videos_mp4_faltantes.txt`. Android não decodifica VC-1/WMA.

## Fluxo para o usuário (honesto)

1. **Jogar 1ª vez**: a cutscene ainda aparece cinza/shim (limitação
   honesta, registrada na legenda do botão nos 5 idiomas), mas o
   runtime captura o WMV do próprio jogo do usuário para
   `user/videos_wmv/<hash16>.wmv`.
2. **Launcher > Dados e cache > Converter cutscenes** (botão mostra
   capturadas/prontas/faltantes): converte no aparelho para
   `user/videos_mp4/<hash16>.mp4`, com progresso por arquivo.
3. **Jogar de novo**: o override MP4 existente toca o vídeo.

Nenhum arquivo do jogo é baixado, embutido ou distribuído: captura e
conversão usam só os arquivos do próprio usuário, no aparelho dele.

## O que foi implementado

### 1. Captura no runtime (`re2_compat.c` + `runtime/src/hp_mf_capture.h`)
- GUID ASF detectado e MP4 ausente ⇒ escreve o stream em chunks de
  256 KiB direto para `videos_wmv/.capture_XXXXXX` (`.part`), sem
  bufferizar 61–119 MiB em RAM; rename atômico para `<hash16>.wmv`
  só se completo (byte-exato vs. tamanho reportado, cap 512 MiB).
- Decisão após o hash de 64 KiB (lógica pura em `hp_mf_capture.h`,
  host-testada): pula se MP4 válido já existe, se o WMV já foi
  capturado, se >512 MiB, se falta espaço (com margem de 64 MiB) ou
  se `HP_MF_CAPTURE_WMV=0` (kill-switch = comportamento anterior
  exato). Short reads <16 B antes da detecção são prefixados do
  header, então o `.part` é o stream desde o byte 0.
- Falha de disco ⇒ apaga o `.part`, shim continua; reprodução não
  muda em nenhum caminho. Logs `[mf-codec]` claros (capturado MiB/s,
  motivo de skip, descarte incompleto).
- Custo: a chamada `MFCreateSourceReaderFromByteStream` da 1ª vez
  lê o stream inteiro (antes parava nos 64 KiB) — a cutscene cinza
  pode demorar mais para "passar" nessa única vez. Tempo real no
  G99 desconhecido; o log registra os segundos.

### 2. Launcher (visual amarelo slim, 42 itens intactos + 1 ação)
- Botão **Converter cutscenes** em Dados e cache (`pages[3]`),
  legenda explicando o fluxo e a limitação da 1ª vez; rótulo com
  contagens ao vivo (capturadas/prontas/faltantes da lista),
  atualizado ao abrir/retornar do jogo; progresso no botão e no
  status durante a conversão; Play desabilitado enquanto converte.
- Strings novas (6 chaves) nos 5 idiomas, paridade e format
  specifiers verificados (510 chaves × 5, após as 3 strings
  de cancelamento da correção abaixo).
- `CutsceneConverter.java` (Java puro, host-testável): scan
  (pendentes/prontas/faltantes), conversão via `.part` + validação
  ftyp (mesma do override) + rename; WMV só é apagado depois do MP4
  válido no lugar; falha mantém o WMV (retry possível).
- `CutsceneNative.java`: bridge JNI fail-loud — sem
  `libhp_cutscene.so` no APK, `available()=false`, o launcher diz
  que o motor não está na build e **nada é convertido nem apagado**.

### 3. Motor de conversão (`android/native/cutscene_jni.c`)
- Decode: **FFmpeg 7.1.1 LGPL v2.1+ mínimo** — demuxer ASF,
  decoders VC-1/WMV3 + WMA (wmav1/wmav2/wmapro/wmalossless), parser
  VC-1, protocolo file, swscale/swresample. Sem `--enable-gpl`,
  sem libx264, sem binário pré-compilado.
- Encode: **MediaCodec** H.264 (NV12, bitrate por resolução/fps,
  teto 14 Mbps) + AAC-LC 160 kbps, mux **MediaMuxer** MP4 — o mesmo
  stack que o override toca. Fila pré-muxer p/ samples antes dos
  dois formatos, pts monotônico por trilha, A/V rebased no 1º pts
  de vídeo, progresso por pts/duração, códigos de erro distintos
  (-1..-8) logados (`hp-cutscene`) e mostrados no status.
- Fonte pinada: tarball oficial `ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz`,
  sha256 `733984395e0dbbe5c046abda2dc49a5544e7e0e1e2366bba849222ae9e3a03b1`
  (calculado do tarball oficial em 2026-12-19), verificado fatal em
  `tools/fetch_deps.sh` **só com `HP_CUTSCENE_FFMPEG=1`** (build
  padrão/CI atual byte-idêntico). Cross-compile em
  `tools/build_ffmpeg_android.sh` (NDK, arm64, api29, gate de
  licença LGPL no configure). CMake compila `hp_cutscene` só se
  `third_party/ffmpeg-android` existir; `build_android_so.sh`
  empacota a lib e falha se o FFmpeg estiver presente mas a lib não.
- Licença registrada em `THIRD_PARTY_NOTICES.md`.

## Provado neste ambiente (sem NDK/JDK do projeto)

- `tools/test_cutscene_capture.c`: **28 checks OK** (FNV vetores
  conhecidos, GUID, nomes, decisões, completude).
- `tools/TestCutsceneConverter.java` compilado e rodado com JDK 17
  temporário: **23 checks OK** (scan, gate sem motor, falha mantém
  WMV, sucesso apaga WMV, lixo rejeitado, cancelamento antes/durante,
  falha de áudio -9 mantém WMV). `CutsceneNative.java`
  compila junto.
- FFmpeg 7.1.1: tarball oficial baixado, sha256 calculado; configure
  mínimo no host com as mesmas flags de componentes ⇒
  `License: LGPL version 2.1 or later`, só ASF+VC-1/WMA; `make`
  host completo OK (libs 14M/2.9M/4.6M/561K/4.8M); programa de
  checagem confirma os 6 decoders + demuxer ASF + licença LGPL nas
  libs compiladas.
- `cutscene_jni.c`: syntax-check limpo contra os headers reais do
  FFmpeg 7.1.1 compilado + stubs NDK/JNI. `re2_compat.c` (com a
  captura, `-D__ANDROID__` + stubs de mídia): syntax-check limpo.
- `audit_clean_tree.py` **PASS**, `git diff --check` limpo,
  `sh -n` nos scripts, paridade de strings OK.
- Regras duras intocadas no diff: 5 flags tela-preta, cache
  `re2jit-v8`, `samplerLodBias=0.00`, `useEarlyDiscard=False`,
  padrão DXVK 3.2.1+FristOneRR / fallback 2.6.9+faux123 rc17,
  ResizeBuffers/resolução/swapchain/`re7.exe`, versão (sem bump),
  nenhum item removido (42 linhas + 1 nova).

## Pendente: CI e celular (nada disso está provado)

1. **CI**: ligar o gate quando o Eai mandar subir — no workflow
   (arquivo gate-preservado, não tocado aqui): rodar
   `HP_CUTSCENE_FFMPEG=1 sh tools/fetch_deps.sh` e
   `sh tools/build_ffmpeg_android.sh` antes de
   `tools/build_android_so.sh`, e incluir `libhp_cutscene.so` no
   gate de libs do APK. Sem isso, a build sai sem motor e o botão
   avisa honestamente (captura funciona; conversão, não).
2. **Cross-compile Android do FFmpeg** nunca rodou (sem NDK aqui):
   flags validadas no host; risco de ajuste fino no NDK 27.
3. **Celular (G99 e Adreno)**: captura real (tempo da 1ª vez,
   arquivo íntegro), conversão real (stride/slice-height do encoder
   H.264 é o ponto frágil conhecido; tempo de conversão de
   61–119 MiB no G99 desconhecido — pode levar minutos), MP4 tocando
   pelo override com imagem+áudio em sync. Um teste por vez, com log
   (`[mf-codec]` captura + `hp-cutscene` conversão).

## Riscos

- **Disco**: cada WMV capturado ocupa 61–119 MiB temporários até
  converter (depois é apagado); várias cutscenes capturadas antes de
  converter somam. Mitigado: skip sem espaço, contagens no botão.
- **Tempo/temperatura**: decode VC-1 em software + encode H.264 no
  G99 pode ser lento e esquentar; sem medição, sem promessa.
- **Licença**: FFmpeg LGPL v2.1+ com link estático na
  `libhp_cutscene.so` — LGPL permite, mantendo aviso + fonte
  correspondente (tarball pinado + scripts). Confirmar antes de
  redistribuir publicamente; nenhuma parte GPL entra.
- **Sync/qualidade**: bitrate e rebase de pts são heurísticas até o
  teste no celular provar.

## Arquivos

Novos: `runtime/src/hp_mf_capture.h`,
`android/app/src/main/java/ch/plum/re7recomp/CutsceneConverter.java`,
`.../CutsceneNative.java`, `android/native/cutscene_jni.c`,
`tools/build_ffmpeg_android.sh`, `tools/test_cutscene_capture.c`,
`tools/TestCutsceneConverter.java`, este relatório.
Alterados: `runtime/src/re2_compat.c`, `Launcher.java`,
`android/native/CMakeLists.txt`, `tools/fetch_deps.sh`,
`tools/build_android_so.sh`, `THIRD_PARTY_NOTICES.md`, strings ×5.

Nota: a árvore tinha trabalho concorrente de outro agente
(`tools/render_amarelo_slim.py` e fundo slim no `Launcher.java`) —
não foi tocado nem revertido por esta tarefa.

## Correções das ressalvas ALTAS da revisão (2026-12-19, local)

### 1. Áudio indecodificável e saída vazia agora são FALHA
- Trilha de áudio presente mas decoder indisponível, falha de
  resampler, erro de `send_packet`/`receive_frame` de áudio ou de
  `swr_convert` ⇒ código distinto **-9** com log `hp-cutscene`
  ("WMV preserved"); nunca mais converte só vídeo e apaga o WMV.
- Guardas de zero ⇒ código **-10**: zero frames de vídeo
  decodificados, zero samples de áudio decodificados havendo
  trilha, ou zero samples codificados escritos por trilha
  (vídeo, ou áudio quando há encoder de áudio) antes do
  `AMediaMuxer_stop`.
- Em qualquer código != 0 o `CutsceneConverter` já descartava o
  `.part` e mantinha o WMV; isso continua valendo para -9/-10
  (coberto no teste host: -9 conta falha, WMVs mantidos, código
  aparece no `firstFailure`).

### 2. Timeouts finitos + cancelamento cooperativo
- Todas as esperas MediaCodec têm deadline de **15 s sem
  progresso** (`ENC_WAIT_TIMEOUT_MS`, relógio monotônico):
  dequeue de input de vídeo/áudio/EOS, drain de output e drain
  final até EOS (antes: loops infinitos e guard fixo de 2000
  voltas com código genérico). Expirar ⇒ código distinto **-11**
  com log nomeando a espera. Progresso (chunk de áudio
  enfileirado) renova o deadline.
- Cancelamento: flag atômica (`stdatomic.h`) checada no loop
  principal de decode e em todas as esperas acima; JNI novo
  `nativeCancel`/`nativeResetCancel` + `CutsceneNative.cancel()`
  (volatile Java + flag nativa). O reset acontece na UI thread
  antes de habilitar o botão Cancelar e iniciar o worker, para
  um toque rápido não ser apagado; `nativeConvert` não reseta.
  Cancelar ⇒ **-12**, `.part` descartado, WMV mantido, resto do
  lote intocado, arquivo cancelado não conta como falha.
  Single-flight reforçado no nativo (**-13** se já convertendo).
- Launcher: botão **Cancelar conversão** (linha própria em Dados
  e cache, visível só durante a conversão, `setBusy` não o
  desabilita), status "Cancelando…", mensagem final de
  cancelado com quantas converteram antes; Play reabilitado no
  callback de fim (via `refresh()`, respeitando o gate de
  instalação) ao cancelar ou falhar. Strings novas (3 chaves)
  nos 5 idiomas: 510 chaves × 5, paridade e format specifiers
  verificados por script.
- Cleanup em todos os caminhos (sucesso/falha/timeout/cancel):
  `conv_cleanup` para e deleta os codecs, deleta o muxer sem
  stop quando incompleto, libera a fila pré-muxer e fecha o fd;
  o `.part` incompleto é descartado pelo Java.

### Validação local desta correção
- `cutscene_jni.c`: syntax-check limpo (`gcc -fsyntax-only
  -Wall -Wextra`) contra headers reais do FFmpeg 7.1.1 host +
  stubs NDK/JNI existentes em `/tmp`.
- `tools/TestCutsceneConverter.java`: **23 checks OK** com JDK
  17 temporário (15 anteriores + 8 novos: pré-cancelado não toca
  em nada, cancelamento no meio mantém WMVs e apaga `.part` sem
  contar falha, -9 mantém WMVs). `CutsceneNative.java` compila
  junto; `Launcher.java` parse-check OK (sem SDK Android aqui,
  compilação completa é da CI).
- `audit_clean_tree.py` PASS, `git diff --check` limpo, paridade
  de strings OK. Regras duras intocadas (grep nos arquivos
  alterados: flags tela-preta/cache/samplerLodBias/
  useEarlyDiscard/ResizeBuffers ausentes; sem bump, sem commit,
  sem push; trabalho concorrente do fundo slim não tocado).

### Continua não provado (CI/celular)
- Cross-compile Android do FFmpeg e do `cutscene_jni.c` com as
  novas chamadas JNI (CI), e o comportamento real no aparelho:
  tempo de conversão, stride do encoder, sync A/V.
- Se 15 s sem progresso é folga suficiente no G99/Adreno para
  nunca dar falso -11 num encoder apenas lento (hipótese
  razoável pela profundidade da fila de input, sem medição).
- Cancelamento/timeout no aparelho de verdade, incluindo o
  risco residual de `AMediaCodec_stop` no cleanup bloquear num
  codec realmente travado (não há como forçar de fora; nesse
  caso o -13 impede uma segunda conversão concorrente, mas a
  thread pode ficar presa no stop).
- Áudio muito curto preso no delay do resampler (zero samples
  de saída) falha com -10 e mantém o WMV, em vez de flush do
  swr: seguro, mas uma cutscene assim nunca converteria sem
  ajuste futuro.

## Correção do MÉDIO da revisão: Play/gate + recriação da Activity (2026-12-19, local)

Revisor aprovou áudio -9, zero -10, timeouts -11, cancelamento
-12/-13, cleanup e regras duras; achou 1 MÉDIO: Play podia
reabilitar no meio da conversão e a recriação da Activity
quebrava o single-flight Java. Corrigido sem tocar no que foi
aprovado, sem bump, sem commit/push, fundo slim concorrente
intacto:

### 1. Play nunca reabilita durante a conversão
- `refresh()`: gate logo no início — convertendo, reexibe o
  estado de conversão (Play/Converter desabilitados, Cancelar
  visível, progresso no status) e retorna, sem sobrescrever o
  status nem disparar unpack de pack encontrado. Vale para o
  `refresh()` do `onResume` (sair/voltar) e do `onCreate`
  (recriação). O `play.setEnabled(...)` final também ganhou
  `&& !cutsceneConverting`.
- `setBusy()`: Play ganhou `&& !cutsceneConverting` (Converter
  já tinha); Cancelar é reexibido visível enquanto converte,
  desabilitado só se o cancel já foi pedido.
- Callback do `unpack()`: Play ganhou `&& !cutsceneConverting`
  e o status final não sobrescreve o de conversão.
- Defesa em profundidade: `startGame()` retorna cedo se
  convertendo (autostart/launch-mode não lançam o jogo sobre o
  encoder mesmo com o botão desabilitado). Varredura: todos os
  `play.setEnabled(true...)` do arquivo estão gated; todos os
  `convertCutscenesBtn.setEnabled(true)` idem.

### 2. Estado resistente à recriação (single-flight de verdade)
- `cutsceneConverting`/`cutsceneEngine` viraram **estáticos**
  (+ arquivo/percentual atuais estáticos e `WeakReference` da
  instância viva). Girar 180°/tema/fonte/idioma recria a
  Activity, mas a nova instância enxerga a conversão em
  andamento: `onResume` registra a instância viva e
  `updateCutsceneButton()`/`refresh()` reexibem Converter
  desabilitado com progresso, Cancelar alcançável (engine
  estático; desabilitado se cancel já pedido) e Play
  desabilitado.
- Progresso grava primeiro no estado estático e posta para a
  instância viva; o callback de fim limpa só o próprio estado
  (identidade do engine), resolve a instância viva **na
  execução** do post (recriação entre post e run recebe o fim:
  Play volta, Cancelar some, mensagem final — que agora é
  escrita depois do `refresh()`, sem ser sobrescrita por ele).
- Segunda linha de defesa em `CutsceneConverter`: guarda
  atômica estática (`AtomicBoolean`) reivindicada antes de
  scan/qualquer toque em arquivo. Segundo `convertAll`
  concorrente retorna `Result.alreadyRunning` sem tocar em
  nada — em especial **não apaga o `.part`** do lote em
  andamento antes do -13 nativo. Se isso acontecer, o Launcher
  não limpa o estado alheio nem esconde o Cancelar.

### 3. Teste corrigido + cobertura nova
- O check ".part apagado no cancel" testava o hash D, mas quem
  convertia era outro arquivo: `hashD` virou `ffff...` (ordem
  de scan: B `fedc...` < D `ffff...`), então B é de fato quem
  converte no cancel do meio e o assert agora é a deleção do
  `.part` do B.
- Novo teste single-flight: segundo `convertAll` reentrante
  durante a conversão retorna `alreadyRunning`, não chama o
  engine, mantém o `.part` do lote em andamento e a guarda é
  liberada ao fim.

### Validação local desta rodada
- `tools/TestCutsceneConverter.java`: **30 checks OK**
  (23 anteriores + 7 novos) compilado/rodado com JDK 25 do
  workspace, junto de `CutsceneConverter.java` e
  `CutsceneNative.java`.
- Parse-check OK: `Launcher.java`, `CutsceneConverter.java`,
  `CutsceneNative.java`, `TestCutsceneConverter.java`
  (compilação completa do Launcher é da CI; sem SDK aqui).
- `audit_clean_tree.py` **PASS** (323 arquivos),
  `git diff --check` limpo, paridade de strings **510 chaves
  × 5 idiomas** com format specifiers idênticos (nenhuma
  string nova nesta rodada).
- Sem bump (1.0.16/code 88 intactos), manifest não tocado,
  regras duras intocadas, 42 configurações intactas, só
  música. Nada commitado/pushado/subido.

### Continua não provado (CI/celular)
- Recriação real no aparelho durante conversão (rotação/tema/
  idioma) e o comportamento do encoder com a Activity
  destruída — o desenho cobre por estado estático, mas só o
  teste no celular prova.
- O restante da lista anterior (cross-compile FFmpeg, tempo/
  stride/sync no G99 e Adreno, folga dos 15 s do -11).
