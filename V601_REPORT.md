# Build 6.0.1 / code 68 (2026-12-17 noite, programador)

Base: `exp/integra-fila-0516` @ `17e4912` (6.0.0/code 67, verde).
Motivo: tela preta voltou no teste do Eai na 6.0.0; ordem dele:
desativar SÓ o IO cache e subir 6.0.1, mais fundo novo tipo 2
(escurece e volta) sem bordas/centralizado com música constante.
Sem promessa de FPS: o teste no celular decide. **Sem push nesta
etapa** (upload só após revisor independente aprovar e ordem do Eai).

## Commits (um por tarefa)

| Commit | O que |
|---|---|
| `4b226d9` | `HP_IO_CACHE` OFF por padrão (só ele) |
| `31be5b2` | fundo tipo 2 sem bordas 1600x720, vídeo mudo |
| `cdd7721` | bump `6.0.1` / code 68 |
| (este) | relatório V601 |

## 1) HP_IO_CACHE OFF por padrão

`android/native/android_main.c`: `defaults_on_600()` virou
`defaults_on_601()`. `HP_IO_CACHE` saiu da lista ON e entra com
`setenv("HP_IO_CACHE","0",0)` explícito — necessário porque
`runtime/src/io_cache.c` trata unset como **ligado**
(`env_off()` só desliga com valor `0`); só tirar da lista ON não
desativaria nada. Ordem provada: `env_from_property()` roda antes
e todo default é `setenv(...,overwrite=0)`, então property
explícita sempre vence:

- reativar p/ bisect: `debug.re7recomp.env HP_IO_CACHE=1`
- kill-switch dos demais: `debug.re7recomp.env NAME=0`

Continuam ON por padrão: `HP_TOPO`, `HP_SPIN32`, `HP_ADPF_MULTI`,
`HP_UCLAMP`, `HP_SWAPCHAIN_MAX3` (MAILBOX, autorizado),
`HP_NEON_COPY`, `HP_DIRCACHE`. JIT-deep/direct-link continuam
FORA/OFF (gate próprio no JIT, unset = off). Cache segue v8,
nada apagado.

### Risco restante (honesto)

NEON e DIRCACHE são suspeitas da tela-preta 0.5.15/0.5.16 e
**continuam ligadas** nesta build — se a tela preta voltar na
6.0.1, o IO cache não era (sozinho) o culprit e o próximo bisect
é `HP_NEON_COPY=0` e depois `HP_DIRCACHE=0`, um por vez via
property, sem rebuild. Também não está provado que o IO cache
era o culprit: ele é só o primeiro a sair, por ordem do Eai.

## 2) Fundo tipo 2 (escurece e volta), sem bordas, música constante

Gerado da base `previa-fundo-animado-launcher.mp4` (1364x768,
5,875 s) — NÃO da prévia com rótulo/música. Loop final salvo p/
conferência em `~/workspace/re7-canva-launcher/fundo-tipo2-final.mp4`:

- **1600x720 (20:9, proporção da tela ~2400x1080)**, H.264 High
  level 4.0, yuv420p, 24 fps, **5,875 s, 2.584.380 bytes**,
  sha256 `a0e5d9b38ed2e0a55253818230978eede690b8d72b19e937d602e46d6d0cf392`.
- **Sem bordas e centralizado**: crop central da base
  `1364x614 @ y=77` (remove céu/grama simétrico) antes do zoom;
  mansão centrada, silhueta inteira no enquadramento inicial,
  imagem preenche os quatro lados (frames início/meio/fim
  conferidos visualmente; sem barras pretas laterais/topo/base).
  O `applyCoverTransform` da View já fazia cover-crop simétrico
  centrado — com asset 20:9 ele é identidade no aparelho do Eai
  e em outras proporções corta, nunca letterbox.
- Zoom-in lento contínuo 1,00→1,12 ao longo do ciclo; escurece
  até o preto nos últimos ~0,6 s, reseta no escuro e clareia nos
  primeiros ~0,6 s (tipo 2 aprovado). Luma média medida:
  t=0 → 0; t=0,7 → 70,9; t=5,2 → 74,7; t=5,83 → 4,8.
- **Vídeo mudo**: 1 stream só (vídeo), sem trilha de áudio.
  **Música constante e separada**: `LauncherAmbientAudio`
  (piano+vento, `setLooping(true)`) não foi tocada; ela segue
  independente do loop/reset do vídeo. Volume do MediaPlayer do
  fundo continua pinado em 0, sem audio focus.
- Assets `launcher_bg.mp4.b64.part01..04` substituídos (4 partes
  de 872.795 bytes, abaixo do cap de 2 MiB/arquivo da auditoria);
  `EXPECTED_BYTES=2584380`, `CACHE_NAME=launcher_bg_v2.mp4`
  (cache velho v1 não é reutilizado). Sem gating por animation
  scale (inalterado).

## 3) Versão

`android/app/build.gradle.kts`: `versionName "6.0.1"`,
`versionCode 68` (único, nunca reutilizado).

## Regras intactas (conferido no diff `17e4912..HEAD`)

ResizeBuffers/resolução/SurfaceView/`re7.exe` intocados (só
comentário/log citam swapchain cap3 MAILBOX já autorizado);
`samplerLodBias=0.00` e `useEarlyDiscard=False` intocados;
VRAM 1800 intocado; cache v8 mantido, v5/v8 não apagados;
JIT-deep/direct-link fora; frame generation fora.

## Linhas de log pra conferir no celular

- `[6.0.1] defaults effective: HP_TOPO=1 HP_SPIN32=1 HP_ADPF_MULTI=1 HP_UCLAMP=1 HP_SWAPCHAIN_MAX3=1 HP_NEON_COPY=1 HP_DIRCACHE=1 HP_IO_CACHE=0 (...)`
- `[tela-preta] suspects effective: W64_JIT_DEEP=0(unset) ... HP_NEON_COPY=1 HP_DIRCACHE=1 HP_IO_CACHE=0 (6.0.1: ...)`
- `[io-cache] save_memcache=off ... pak_cache=off ...` (consequência do `HP_IO_CACHE=0`)
- LauncherBg (logcat): `decode ok (2584380 bytes)`,
  `prepared 1600x720`, `first frame (...); covering photo`

Se `HP_IO_CACHE` aparecer `=1` sem property setada, algo regrediu.
Com `debug.re7recomp.env HP_IO_CACHE=1` ele tem que aparecer `=1`
e `[io-cache]` voltar a `on` (reativação manual provada no harness).

## Testes locais (sem build APK; prova de build é o CI)

- `tools/audit_clean_tree.py`: PASS (229 files) antes de cada commit.
- Harness extraindo `defaults_on_601()` real do arquivo:
  padrão → gates `=1`, `HP_IO_CACHE=0`, `W64_JIT_DEEP` unset;
  com property explícita simulada (`HP_IO_CACHE=1`,
  `HP_NEON_COPY=0`) → valores explícitos preservados. PASS.
- `tools/test_io_cache.c` compilado e rodado: `ALL OK`
  (o cache em si não mudou; só o default).
- `ffprobe` do vídeo final: h264 1600x720 24 fps 5,875 s,
  1 stream (sem áudio), 2.584.380 bytes.
- Decode base64 das 4 partes: 2.584.380 bytes, sha256 idêntico
  ao `fundo-tipo2-final.mp4`.
- Frames início/meio/fim + luma: sem bordas, centrado, fade
  out/in de ~0,6 s confirmado.
- `android_main.c`/Java não compilam no host (SDL3/Android SDK
  ausentes aqui) — mudanças revisáveis no diff; prova é o CI.

## Nota pós-push: falha do CI e correção do gate (mesma 6.0.1/code 68)

O primeiro push da 6.0.1 (`f779611`) falhou no CI run
`50192150520`, no gate Verify:
`launcher asset launcher_bg.mp4.b64.part01 decoded to 2584380 bytes, expected 5524453`.
Causa: `.github/workflows/build-lazy-apk.yml` (`check_b64_asset`
do fundo) ainda esperava o tamanho do vídeo antigo (5.524.453);
o Java já estava certo (`EXPECTED_BYTES=2584380`,
`CACHE_NAME=launcher_bg_v2.mp4`). Correção: gate atualizado para
`2584380`, conferido localmente decodificando as 4 partes
(2.584.380 bytes, sha256 idêntico ao da seção 2). Varredura no
repo por `5524453`/`launcher_bg_v1`: nenhum outro gate/código vivo
com o tamanho/nome antigo (só relatórios históricos). Versão
**não** mudou — 6.0.1/code 68 ainda não foi entregue verde, é a
mesma build; prova continua sendo o próximo CI.
