# Correção do contador de FPS — só frame real conta

Data: 2026-12-20. Branch `exp/aot-compilar-tudo`. **Local, nada commitado/subido, sem bump de versão.**

## Causa

Em `gfx/hp_d3d11.cpp`, `hp_native_present()` somava 1 ao contador de frames
(`g_frame`, exportado como `hp_present_count()`) em **toda** chamada de
Present/Present1, inclusive:

- `DXGI_PRESENT_TEST` — sondagem, não apresenta frame nenhum;
- Present que falhou (`hr != S_OK`), incluindo `DXGI_STATUS_OCCLUDED`
  (DXVK pulou o present porque não há superfície).

O HUD divide esse contador pelo tempo (`hp_fps_meter.h`), então cada sondagem
ou falha inflava o FPS mostrado. Não está provado que o RE7 usa PRESENT_TEST
com frequência — por isso a correção também **conta os ignorados** e imprime
os totais no log (ver abaixo), pra próxima sessão no celular responder isso
com dado, não com chute.

## Decisão: opção (a) — condicionar o próprio `g_frame`

Escolhida a (a): o incremento de `g_frame` só acontece em present real e
bem-sucedido (não-TEST e `hr == S_OK`). A (b) (contador separado só pro HUD)
foi recusada porque exigiria campo novo na vtable do backend
(`gfx/hp_dxvk_api.h`) + plumbing em `native_call.c`/`android_main.c`, e ainda
deixaria todos os outros consumidores com a taxa inflada e inconsistente com
o HUD. Investigando **todos** os usos, nenhum precisa que TEST/falho avance
o contador; vários são prejudicados por isso hoje:

### Usos de `g_frame` / `hp_present_count()` encontrados

Internos (`gfx/hp_d3d11.cpp`, linhas de antes da correção):

- `:151` definição; `:1154` incremento (o bug); `:899` exporta `hp_present_count()`.
- `:163` janela do trace D3D (`HP_D3DTRACE`); `:259` número do frame na linha
  `[tr]`; `:310/:336` dump de render target por frame — diagnóstico, número
  de frame real é o correto.
- `:248/:489/:500` `touch_frame` do cache de trace (expiração por idade em
  frames) — sondagem não deve envelhecer entrada.
- `:510` reset do contador de draws quando o frame muda — sondagem/falha não
  é frame novo, não deve resetar.
- Dentro de `hp_native_present`: logs `[spike]`/`[stutter]` (`f%lu`), sweep
  do cache frio a cada N frames, marcos `%lu presents`, linha periódica
  `%.1f fps` — todos ficam mais honestos com frame real (e ganharam gate
  pra não re-disparar quando o contador fica parado, ver abaixo).

Externos (via `hp_present_count()`):

- **FPS/HUD**: `android/native/android_main.c:866` (`nativeGetFpsTenths` →
  `hp_fps_meter_sample`) — o bug relatado.
- **Boot**: `android_main.c:343` (limpa marcador `.system_boot_incomplete` —
  present falho não prova que o driver validou o cache), `:692` (só trata
  janela escondida depois do primeiro present), `:993` (boot stage 100; o
  comentário já dizia "first **real** DXGI present happened").
- **Aux-gate**: `android/native/aux_gate.c:128` — taxa de presents pra
  detectar colapso de frame; sondagem mascararia o colapso. `presents==0`
  = boot.
- **Dynprio**: `android_main.c:358/638/663` → `w64_dynprio_note`
  (`runtime/src/k32_sync.c:2019`) — FPS da máquina de demote (hoje demote
  desligado por padrão, mas a taxa tem que ser real quando ligado).
- **Precompile JIT**: `android_main.c:356/637/662` → `jit/src/precompile.rs`
  — duty-cycle por FPS (>=25 fps sustenta, <10 alivia; `presents==0` = boot).
  Taxa inflada estacionaria o precompile cedo demais.
- **Wave4/wave3**: `android_main.c:353/365` — delta de presents (pressão de
  frame, detecção de transição/loading).
- **Áudio wave6**: `runtime/src/wasapi.c:563`, `xaudio2.c:290` via
  `hp_w6_presents()` — backpressure por idade/FPS do present;
  `presents==0` = boot, nunca segura áudio.
- **Wave7**: `runtime/src/core.c:187` via `hp_w7_presents()` — concorrência
  auxiliar amarrada ao frame.
- **Input**: `runtime/src/xinput.c:40/60/89` — botão segurado por 2 frames
  apresentados; `runtime/src/user32.c:1470` — espera N frames entre
  down/up de clique (tem teto de 1 s, não trava).
- **Guest sampler** (mudança local pré-existente, não tocada):
  `runtime/src/hp_guest_sample.c:352/386` — janela em frames.

Conclusão: todo consumidor quer "frames que chegaram na tela". Mudar a
semântica de `g_frame` pra isso é a correção, não um efeito colateral.

## O que mudou

1. **`runtime/src/hp_present_count.h`** (novo) — regra pura, sem globais, no
   padrão de `hp_drs_shadow.h`: classifica cada Present em real / TEST /
   occluded / failed e mantém os 4 contadores. TEST ganha do `hr` (sondagem
   não apresenta nada, retorne S_OK ou OCCLUDED). `DXGI_STATUS_OCCLUDED` é
   HRESULT de "sucesso parcial", mas nenhum frame chegou na tela: **não
   conta**, vai pro tally `occluded` — mesmo tratamento que o resto de
   `hp_native_present` já dava a `hr != S_OK` (release do frame-latency
   waitable e log de present ruim). `DXGI_ERROR_WAS_STILL_DRAWING`
   (DO_NOT_WAIT) também não conta: o frame não foi apresentado, quem conta
   é a retentativa.
2. **`gfx/hp_d3d11.cpp`** — `hp_native_present()` usa o header: `g_frame` e o
   anel de timestamps da mediana do HUD só avançam em present real (antes a
   mediana excluía TEST mas aceitava occluded/falho, o que encolhia o tempo
   de frame mostrado). Gates novos onde o código assumia que `n` sempre
   avançava: sweep do cache frio, marcos `%lu presents` e a janela periódica
   de 300 frames (sem gate, re-disparariam a cada sondagem/falha na
   fronteira). Formatos das linhas `%lu presents` e `%.1f fps` **inalterados**
   (são parseados por `LogSummary.java`); a linha nova de ignorados evita
   `" presents"` e final `" fps"` pra não ser confundida com elas.
   `static_assert` amarra as constantes do header aos valores DXGI reais.
3. **`tools/test_present_count.c`** (novo) — teste host focado, padrão dos
   existentes.

Telemetria dos ignorados (leve, sem spam): totais acumulados
`test=/occluded=/failed=` impressos junto da linha periódica de fps que já
existia (a cada 300 frames reais, só se algum ignorado > 0), mais **uma**
linha única no primeiro PRESENT_TEST da sessão. Se numa sessão normal os
totais ficarem zerados/baixos, o bug não afetava o número do Eai; se
crescerem junto do gameplay, afetava — e agora o HUD já está honesto de
qualquer forma.

Deliberadamente **não** mexido: pacer e ADPF continuam rodando em present
não-TEST mesmo se falhar, e a janela `[stutter]`/`[spike-prof]` continua
incluindo tentativas falhas não-TEST (diagnóstico de tentativas, comportamento
pré-existente; o `f%lu` agora é o número do frame real). O log de present
ruim (`Present #%lu`) agora mostra o último frame real. Nada de
ResizeBuffers/swapchain/resolução/`re7.exe`; as 5 flags black-screen, cache
`re2jit-v8`, `samplerLodBias=0.00`, `useEarlyDiscard=False` e o default
DXVK 3.2.1+FristOneRR intactos. Nada removido.

## Testes (host)

- `tools/test_present_count.c` (gcc C11 `-Wall -Wextra -Werror` + ASan/UBSan):
  **26/26 PASS, ALL OK**. Cobre: present normal conta; TEST com S_OK e com
  OCCLUDED não conta; occluded não conta; E_FAIL/device-removed/still-drawing
  não contam; tearing conta; TEST|tearing não conta; ponta a ponta com o
  `hp_fps_meter.h` (30 frames reais + 30 sondagens + 10 occluded em 1 s lê
  **30.0 fps**, não 70.0); contador fica 0 antes do primeiro frame real
  (forma do gate de boot).
- Header também compilado como C++17 (`-Werror`): OK (é incluído pelo
  `hp_d3d11.cpp`).
- `tools/TestFpsMeter.c`: **ALL OK** (12/12).
- `tools/test_wave6.c` (consome presents): **all checks passed**.
- `tools/test_drs_shadow.c` (mesma área do arquivo): **OK**.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (348 files clean)**
  (revisor reexecutou: 348 — o 347 original era de antes deste relatório
  existir na árvore; o audit conta também arquivos não rastreados).

## O que só CI/celular prova

- Compilação do `hp_d3d11.cpp` de verdade: não há headers D3D11/DXVK neste
  checkout local, então o `static_assert` contra os valores DXGI reais e o
  build dos plugins só o CI prova.
- Se o RE7 usa PRESENT_TEST/falha em gameplay e quanto isso inflava o número:
  só o log do celular responde (linha `ignored present calls` + linha do
  primeiro TEST). Se o FPS mostrado cair um pouco depois disso, não é
  regressão — é o número honesto.
- Boot/overlay/aux-gate/dynprio/precompile com a nova semântica em sessão
  real (esperado: igual ou mais correto; o risco teórico é algum caminho que
  dependesse de present falho pra avançar — nenhum foi encontrado no grep).

## Riscos

- Baixo. A mudança é só de contagem/medição: present, pacer, swapchain e o
  `hr` devolvido ao jogo são os mesmos. Contadores estáticos assumem a mesma
  thread de present que os antigos `static n, bad` já assumiam.
- Se algum backend retornar sucesso parcial diferente de S_OK pra frame
  realmente apresentado, ele deixaria de contar (FPS menor que o real, nunca
  maior). DXVK retorna S_OK em present normal; o tally `failed=` no log
  denuncia se isso acontecer.

## Git status antes/depois

Antes (mudanças locais pré-existentes, **não tocadas**): modificados
`.github/workflows/build-lazy-apk.yml`, `CATALOGO_MESTRE_REPORT.md`,
`android/app/src/main/java/ch/plum/re7recomp/Re7Activity.java`,
`gfx/dxvk/prepare_321.py`, `jit/src/arena.rs`, `jit/src/lib.rs`,
`runtime/src/core.c`, `tools/make_hotfirst_master.py`,
`tools/test_make_hotfirst_master.py`; novos `GUEST_SAMPLER_UAV_REPORT.md`,
`runtime/src/hp_guest_sample.c/.h`, `tools/test_guest_sample.c`,
`tools/test_uav_warn_once.py`.

Depois: exatamente o mesmo, **mais** só os arquivos desta tarefa —
modificado `gfx/hp_d3d11.cpp`; novos `runtime/src/hp_present_count.h`,
`tools/test_present_count.c` e este relatório `FPS_COUNTER_FIX_REPORT.md`.
Nada commitado, nada subido, nenhum dispatch, sem bump de versão.

## Nota do revisor independente (2026-12-20)

Revisão conferiu diff, consumidores de `g_frame`, gates, parser
`LogSummary.java` e reexecutou os testes acima (todos PASS, audit 348).
Única correção do revisor: o número do audit neste relatório (347→348).
Durante a revisão, `android/app/build.gradle.kts` apareceu modificado
(bump 1.0.25-aot.1/code 10097, mtime 14:18 UTC) por outro agente — não é
desta tarefa, não foi tocado pelo programador nem pelo revisor; o "sem
bump" acima refere-se aos 4 arquivos da correção do contador.
