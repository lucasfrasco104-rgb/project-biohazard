# NEW_OPT_WAVE6 — item 5: backpressure de lookahead de áudio/mídia em spikes

Worktree `~/workspace/re7-wave6`, branch `exp/new-opt-wave6`, base `d0bca4c`
(0.5.13-exp/54, **sem bump**). Local apenas: sem commit/push/build/upload.
FPS **não provado** — nenhum teste no celular foi feito.

## Investigação: onde existe lookahead nosso separável

### XAudio2 (caminho de áudio do RE7/Wwise) — SIM, implementado
`runtime/src/xaudio2.c`: o mixer repõe o sink SDL até `target_q`
(`dev_frames*q_mult`, piso 5120 frames ≈ 106 ms a 48 kHz; linhas 169–171)
em rajadas de quanta de 256 frames, disparando os callbacks
`OnProcessingPassStart`/`OnVoiceProcessingPassStart` a cada quantum — é
esse callback que acorda a thread de áudio do guest (Wwise) para
decodificar/submeter PCM à frente (comentário nas linhas ~205–208).
Enquanto o sink já tem dezenas de ms de áudio pronto, esse trabalho é
antecipado/especulativo nosso: pode ser adiado sem tocar no decode
necessário à reprodução atual.

### WASAPI — SIM (mesma forma), implementado
`runtime/src/wasapi.c`: o pump move 1 período (10 ms) ao sink e sinaliza
o evento do cliente, que é o que faz o guest reabastecer/decodificar o
próximo período. Já existia um cap de fila (`q_cap`, ~64 ms nos defaults)
com o mesmo skip; o gate só baixa esse cap durante spike. Período e
semântica do evento inalterados.

### Media Foundation / AMediaCodec (MP4) — NÃO há lookahead separável
`runtime/src/re2_compat.c:809` `mf_vid_decode_next()` roda
**sincronamente dentro** do `ReadSample` do guest (chamada na linha
1233, vtable linha 1376): sem thread, sem fila nossa, decodifica
exatamente o frame que o guest pediu. A alimentação de buffers de
entrada dentro do loop (linha 817) é o necessário para produzir esse
frame (reordenação B-frames/startup do codec) — segurar isso travaria a
cutscene que o guest está esperando. **Não tocado**, por desenho.

### Vorbis — NÃO
`runtime/src/vorbis.c:242` `ov_read_` decodifica sincronamente na
chamada do guest (`stb_vorbis_get_samples_short_interleaved`, linhas
259/264). Sem pré-leitura nossa. Não tocado.

### Prefetch de pak/cache — fora (não repetir wave5)
`android/native/prefetch.c` é warm-up de boot (`hp_prefetch_start`,
linha 340) e a wave5 já pôs gate de spike/thermal nele. Não tocado.
Vídeo/áudio ambiente do launcher não roda durante gameplay/spike.
Não tocado.

## Implementação

Header próprio `runtime/src/hp_wave6.h` (lógica pura, sem lock/alocação,
1 estado por thread de áudio), incluído por `xaudio2.c` e `wasapi.c`.
Nenhuma declaração nova em `w64.h`; `hp_present_count` é declarado weak
no header (definição forte em `gfx/hp_d3d11.cpp:680`, weak 0 em
`xinput.c:24`/`user32.c` — mesmo padrão já existente; sem definição,
lê 0 = fail-open).

- **Sinal de spike** (existente): `hp_present_count()` amostrado no
  próprio loop do mixer/pump. Entra com idade do último present
  ≥ 60 ms **ou** fps < 18 em janela de 250 ms; sai com idade < 40 ms
  **e** fps ≥ 24 (histerese). Caps estáveis de 30/48/60 fps nunca entram.
- **Ação**: só baixa o alvo efetivo de fila para
  `max(low_watermark, target/2)` — XAudio2: `max(LOW_Q, target_q/2)`
  (defaults: 5120 → 2560 frames, 106 → 53 ms; `LOW_Q` é o limiar
  "starved" que o mixer já usava); WASAPI:
  `max(2 períodos, dev_frames, q_cap/2)`. Abaixo do watermark o
  mix/pump prossegue imediatamente em tempo real — decode da reprodução
  atual nunca é segurado, e o sink ainda tem ≥ ~42 ms (defaults) quando
  o trabalho retoma, então não há underrun por desenho. O trabalho é
  **adiado para fora do spike, não eliminado**: em spike longo o mix
  continua em tempo real no watermark baixo.
- **Teto curto + fail-open**: no máximo 400 ms de alvo baixado por vez,
  depois 400 ms no alvo normal mesmo se o spike persistir (protege
  contra sinal de present travado). `presents==0` (boot/loading) nunca
  segura. Gate inativo ⇒ alvo efetivo == alvo antigo, comparação
  idêntica à anterior nos dois call sites.
- **Kill-switch**: `HP_AUDIO_LOOKAHEAD_BP=0` restaura o comportamento
  anterior exatamente (lido uma vez na subida de cada thread; log
  `bp 0/1` na linha de start do mixer/pump).
- **Telemetria rate-limited**: contadores cumulativos `bp_ep`
  (ativações), `bp_supp` (checks segurados que o alvo antigo deixaria
  passar), `bp_cap` (expirações do teto) anexados às linhas de log de
  ~10 s já existentes de `[xaudio2]` e `[wasapi]` (runtime.log). Nenhuma
  linha nova por episódio.

Não tocado: ResizeBuffers/swapchain/resolução/SurfaceView, `re7.exe`,
VRAM 1800, `gplAsyncCache=False`, `minSwapchainLatency=False`, ADPF,
caminho MP4/AMediaCodec, `mali_crash_log.txt`, período N=256 do mixer,
período de 10 ms do WASAPI, callbacks e ordem deles, `HP_AUDIO_Q_MULT`.

## Testes

- `tools/test_wave6.c` (fica na tree): traços sintéticos de
  presents/fila contra `hp_wave6.h` — kill-switch, 30/60 fps nunca
  entra, hitch (inativo < 60 ms, ativo depois, eff=2560, sai na
  recuperação), fila abaixo do watermark suprime 0, congelamento longo
  expira o teto e reativa após cooldown, `presents==0` fail-open, piso
  `LOW_Q` com q_mult=2, histerese 15/20/30 fps, parsing do env.
  `cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
  -fno-sanitize-recover=all` → **all checks passed**. Clang:
  `-fsyntax-only -Wall -Wextra -Werror` ok (runtime ASan do clang não
  instalado neste host; ASan+UBSan rodou no gcc).
- Syntax-check dos arquivos reais com os flags do host
  (`-DW64_LAZY_JIT=1 -Iruntime/include -Iruntime/src -Ithird_party/stb`,
  gcc e clang): `xaudio2.c` e `wasapi.c` ok; warnings apenas
  pré-existentes (`cpu64.h:372`, `X3DAudioCalculate_`, `g_client`),
  nenhum no código novo. Header incluído 2× ok. Objetos compilados:
  referências weak a `hp_present_count` resolvem nas definições weak
  existentes / forte do `hp_d3d11.cpp`.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (148 files clean)**.
- `git diff --check`: limpo. Versão segue 0.5.13-exp/54 (sem bump).

## Ressalvas honestas

- Ganho é **adiamento limitado**: no máximo a folga entre alvo normal e
  watermark (~53 ms de quanta/callbacks nos defaults) sai da janela do
  spike por episódio; em colapso longo o mix em tempo real continua.
  Pode não mover FPS mensurável — só o teste/log no celular decide
  (`bp_ep`/`bp_supp` > 0 em spike + `underruns`/`qlow` sem piorar).
- `OnBufferEnd` também é adiado junto com o mix (buffers aposentam
  quando mixados); mitigado pelo watermark ≥ `LOW_Q` e pelo teto de
  400 ms, mas um voice de buffer único com refill lento do guest é o
  risco teórico a observar no log (`underruns`, `waits`).
- WASAPI provavelmente não é o caminho do RE7 (FMOD/Unity); incluído
  por ser a mesma forma segura, com piso conservador. O relógio
  `played` congela durante o skip — comportamento que o cap antigo já
  tinha, só mais frequente em spike.
- Janela de fps de 250 ms mantém o gate ativo um pouco após a
  recuperação de um hitch (até a janela rolar e fps ≥ 24).

## Itens fora desta wave (registrados, não implementados)

Itens 1, 2, 3, 4, 6 e 7 da fila wave6: **fora** — só o item 5 foi
implementado, conforme a tarefa.
