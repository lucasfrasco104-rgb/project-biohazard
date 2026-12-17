# Áudio item5 — prioridade/afinidade das threads próprias + telemetria

Base: HEAD `38428e1`. Commit local, sem push/CI/bump.

## Evidência (log 0.5.22)
- 142 underruns concentrados no colapso de FPS; `submit_ovf=0`.
- Leitura: a fila de submit nunca encheu — quem faltou foi o produtor
  guest (Wwise), não capacidade do mixer. Underrun aqui só conta com
  `data_voices==0 && queued==0` (mixer sem nada pra mixar e sink seco).
- Confundidor conhecido: o fix dynprio protect-only (commit anterior
  nesta branch) pode por si só desafogar o worker do Wwise. Este item
  não promete zerar underrun; ele corrige placement/prioridade das
  nossas threads e torna o próximo log capaz de provar o que pegou.

## Auditoria (antes)
| Thread | Prioridade | Afinidade |
|---|---|---|
| Mixer XAudio2 (`xaudio2.c`) | `setpriority(-16)` **sem checar retorno nem logar** — se a ROM/RLIMIT só permite nice mais raso, falha EPERM silenciosa e fica o herdado | **nenhuma**: herda a máscara de quem criou o engine; se foi game-main, é o pref=big {A76,A76,escape} — mixer + callbacks Wwise competindo com game-main/present nos 2 A76 |
| Pump WASAPI (`wasapi.c`) | **nenhum pedido** (herda nice do criador guest) | idem, herdada |
| SDL/AAudio (sink) | thread do SDL, sem tid exposto; spawnada no `SDL_OpenAudioDeviceStream` a partir da nossa thread | herda de quem abriu o sink |
| game-main / present-submit | registry dynprio (protect-only) | pref=big (intocado) |

- `mix_hold_max_us` mede só o hold de slice do `g_xamu` (64 frames,
  `sched_yield` entre slices). As seções de callback guest
  (OnVoiceProcessingPassStart/End, OnBufferEnd, sob `g_cbmu`) eram
  invisíveis no log.
- Buffer alvo: `target_q = max(dev_frames*4, 5120)` ≈ 106 ms a 48 kHz,
  `LOW_Q = dev_frames*2`; wave6 baixa o alvo efetivo p/
  `max(LOW_Q, target_q/2)` ≈ 53 ms durante spike, com cap/cooldown
  400/400 ms. Knob `HP_AUDIO_Q_MULT` 2..6 já existe p/ A/B sem rebuild.

## Por que NÃO buffer adaptativo novo
Com `submit_ovf=0` e underrun = produtor parado, alvo maior não cria
dado: só adiciona latência (lip-sync) e rajada de callbacks pedindo
mais decode justamente no colapso. O caminho defensável já existe
(`HP_AUDIO_Q_MULT=5/6` p/ A/B manual). Mexer no wave6 (que baixa o
alvo no spike p/ deferir decode) sem evidência de que ele causou os
underruns seria chute: underrun exige produtor parado >~53 ms, e no
colapso ele para por segundos. O novo `eff_min` no log de 10 s mostra
se a janela de underrun teve alvo rebaixado — evidência antes de mexer.

## Depois
- Novo `runtime/src/hp_audio_prio.h` (parse/ladder puros + apply fino):
  - **Afinidade little+escape** via `w64_thread_affinity_pref(0, role)`
    (mesmo placement de profiler/memreport/cache-save): cluster A55 +
    1 A76 de escape, intersectado com a máscara do processo. Mixer é
    quantum de 256 frames/5,33 ms e pump é 1 período/10 ms; a nice
    −16 preempta trabalho normal no A55 e o escape evita prisão se o
    cluster saturar. Tira o áudio da máscara pref=big: ele deixa de
    dividir deterministicamente os DOIS A76 com game-main/present —
    mas o escape continua sendo 1 A76, então o áudio pode cair nele
    se o cluster little saturar; não "libera o par A76" por completo.
  - **Prioridade verificada em ladder**: tenta −16, depois −12, −8,
    −4, parando no primeiro sucesso; nunca pede nice ≥ atual
    (prioridade só sobe; falha total não muda nada). Antes/depois
    vão pro log de start — o próximo log prova o que pegou no celular.
  - Placement antes do `w64_audio_sink_open` (onde a prioridade sempre
    foi pedida): thread SDL/AAudio spawnada na abertura herda
    placement de áudio em vez da máscara do guest criador.
- Mixer e pump com o mesmo tratamento (`audio-mixer`/`audio-pump`).
- Telemetria mixer (log 10 s): `eff_min` (menor alvo efetivo da
  janela) e `cb_max_us` (pior seção de callback guest da janela,
  incluindo espera no `g_cbmu`; fora o attach único do `cb_cpu`).
- Nenhuma mudança de lock, buffer, período, quantum ou callback.
  Nada de lock-free inventado.

## Kill-switch / bisect (debug.re7recomp.env, lido no start da thread)
- `HP_AUDIO_PRIO=0`: prioridade legada exata (mixer: setpriority(−16)
  sem checar; pump: nenhum pedido). `=1`/unset: alvo −16.
  `=-19..-1`: alvo explícito p/ A/B.
- `HP_AUDIO_AFFINITY=0`: sem chamada de afinidade (máscara herdada,
  legado). `HP_AFFINITY=0` também desliga, como antes.
- Os dois desligados = comportamento anterior + campos novos de log.

## Log esperado
```
[affinity] role=audio-mixer pref=little mask=... result=ok
[xaudio2] mixer thread started (... nice <antes>-><depois> prio_tgt -16 prio_err 0 aff 1)
[xaudio2] last 10.0s: ... target_q 5120 eff_min <5120|2560> ... underruns N mix_hold_max_us N cb_max_us N ...
```
Se `nice` depois ficar raso (ex. `0->-4 prio_err 1` = EPERM no −16/−12/−8),
a ladder pegou o melhor permitido e o log mostra — antes isso era invisível.

## Arquivos
- `runtime/src/hp_audio_prio.h` — novo.
- `runtime/src/xaudio2.c` — placement do mixer, `eff_min`, `cb_max_us`.
- `runtime/src/wasapi.c` — placement do pump.
- `tools/test_audio_prio.c` — harness host.

## Testes
- `cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
  tools/test_audio_prio.c` → all checks passed, como root **e** como
  `nobody` (caminho EPERM da ladder: nunca baixa prioridade, nunca
  passa do alvo, legado não muda estado, gate de afinidade).
- `tools/test_wave6.c` (backpressure) → all checks passed (intocado).
- Compilação host de `xaudio2.c`/`wasapi.c` com as flags do projeto
  → OK (só warning pré-existente de misleading-indentation em
  `X3DAudioCalculate_`, fora do diff).
- `python3 tools/audit_clean_tree.py` antes do commit.
- Prova final é o log no celular (nice/máscara/underruns no colapso);
  sem promessa de FPS nem de underrun zero.

## Não tocado
ResizeBuffers/swapchain/resolução, `re7.exe`, `samplerLodBias=0.00`,
`useEarlyDiscard=False`, GPL off, VRAM 1800, suspeitas tela-preta OFF
(JIT-deep/direct-link/NEON/IO cache), afinidade pref=big de
game-main/present, dynprio, wave6, `HP_AUDIO_Q_MULT`/períodos/quantum.

## Riscos
- Callbacks Wwise rodam na thread do mixer → passam a rodar em
  A55+escape. Se um callback fizer decode pesado síncrono, ele fica
  mais lento que num A76 livre — mas hoje ele disputa o A76 com
  game-main/present; há ~106 ms de fila de folga e o escape permite
  migrar. `cb_max_us` no próximo log mede exatamente isso;
  `HP_AUDIO_AFFINITY=0` reverte sem rebuild.
- Thread SDL/AAudio herda little+escape na abertura do sink (antes
  herdava a máscara do guest criador): ela só drena a fila; mesmo
  kill-switch reverte.
- Ladder pode parar num nice mais raso que −16 se a ROM limitar —
  nunca pior que o legado (que falhava silencioso no mesmo caso).
