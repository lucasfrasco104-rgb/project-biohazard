# Medidor + Áudio + Preset de teste — relatório do programador (local, nada subido)

Branch `exp/aot-compilar-tudo`, árvore `~/workspace/re7-aot-separada`.
Nada commitado/pushado/dispatchado, sem bump de versão. Outro agente revisa.

## Baseline (antes das minhas mudanças)

`git status` já trazia modificações locais = conteúdo já subido na
1.0.25-aot.1/code10097 (medidor, UAV warn-once, correção FPS, catálogo),
porque os pushes foram via conector sem commit local. Nada disso foi
revertido; trabalhei por cima.

```
git diff --stat (baseline): 11 files, 270 insertions(+), 41 deletions(-)
 .github/workflows/build-lazy-apk.yml, CATALOGO_MESTRE_REPORT.md,
 android/app/build.gradle.kts (1.0.24->1.0.25/code10097, baseline, não meu),
 Re7Activity.java, gfx/dxvk/prepare_321.py, gfx/hp_d3d11.cpp,
 jit/src/arena.rs, jit/src/lib.rs, runtime/src/core.c (+53),
 tools/make_hotfirst_master.py, tools/test_make_hotfirst_master.py
Untracked baseline: FPS_COUNTER_FIX_REPORT.md, GUEST_SAMPLER_UAV_REPORT.md,
 runtime/src/hp_guest_sample.{c,h}, runtime/src/hp_present_count.h,
 tools/test_guest_sample.c, tools/test_present_count.c, tools/test_uav_warn_once.py
md5 baseline: hp_guest_sample.c 88b88a09, hp_guest_sample.h 4bc6a23f,
 core.c e1a7b54b, hp_wave6.h 357c065d, xaudio2.c be9bc1f3, wasapi.c 1de57f85,
 android_main.c ff2efa7a, Launcher.java e84e46f4, MaliPreset.java f71f4682,
 test_guest_sample.c acb09145, test_wave6.c dc8fb15d, TestMaliPreset.java db82ba48
```

## Arquivos mudados (só os novos, sobre o baseline)

| Arquivo | O quê |
|---|---|
| `runtime/src/hp_guest_sample.h` | `hp_gs_unblock_sigusr1()` + `hp_gs_window_verdict()` puros/testáveis; doc da falha 1.0.25 |
| `runtime/src/hp_guest_sample.c` | armed flag, unblock main, autoteste, snapshot deferido, WARN/STOP, telemetria sig_* |
| `runtime/src/core.c` | 1 chamada `hp_guest_sample_unblock_self()` no fim de `w64_thread_attach` (core.c:1250) |
| `runtime/src/hp_wave6.h` | exceção de colapso sustentado (fps<12 por 1 s → reserva cheia) + kill-switch |
| `runtime/src/xaudio2.c`, `runtime/src/wasapi.c` | só log: campo `bp_collapse` nas linhas de 10 s |
| `android/.../MaliPreset.java` | `TEST_CPU_CORES=4`, `TEST_VRAM_MB=1500`, `matchesTestPreset()` |
| `android/.../Launcher.java` | botão toggle do preset (salva/restaura cpu+vram), label VRAM 1500, ciclo VRAM inclui 1500 |
| `android/native/android_main.c` | cap DXGI emite valor manual <1800 (10 branches); >1800 = comportamento anterior exato |
| `res/values*/strings.xml` (5 locales) | `vram_1500`, `setting_test_preset`, `caption_test_preset` |
| `tools/test_guest_sample.c`, `tools/test_wave6.c`, `tools/TestMaliPreset.java` | testes estendidos |
| este relatório | — |

## A) Medidor por função — SIGUSR1 bloqueado

Hipótese sustentada pelo log 1.0.25 (sent=1.401.967, samples=0 em 43
janelas): `pthread_kill` retornando sucesso só prova enfileiramento;
SIGUSR1 bloqueado na máscara das threads guest (herdada Java/ART)
nunca roda o handler.

Desenho (mínimo, opt-in default OFF intacto, `HP_GUEST_SAMPLE=0` vence):

1. **Desbloqueio só em thread guest, só com handler instalado.**
   `hp_guest_sample_start()` instala o handler, arma (`g_armed`) e
   desbloqueia a thread chamadora — que é a guest main
   (`w64_run_entry` chama start nela, depois do attach dela).
   Toda guest thread posterior desbloqueia no próprio
   `w64_thread_attach` (core.c:1250) via
   `hp_guest_sample_unblock_self()`, no-op se não armado. Não existe
   API para mudar máscara de outra thread; attach (self) é o único
   lugar correto e cobre threads criadas por host não-guest também.
   Threads não-guest nunca são tocadas. Log `armed; guest main
   thread SIGUSR1 unblocked (sig_was_blocked=N)` — `sig_was_blocked>=1`
   no celular confirma a hipótese direto.
2. **Autoteste antes de sinalizar qualquer guest:** thread sampler
   desbloqueia a si, `raise(SIGUSR1)` com flag de selftest (handler
   conta hit, não conta sample), confere `handler_hits`. Falhou →
   log `SELFTEST FAILED`, desarma e sai; nenhuma guest é sinalizada.
3. **Snapshot deferido:** rebuild do snapshot JIT (282k entradas,
   snap_ms mediana 99 ms/máx 760 ms na 1.0.25) só depois que uma
   janela confirma `samples>0` (`delivery CONFIRMED`). Primeira
   janela classifica `no_index`, o que já prova entrega.
4. **Parada honesta:** janela `sent>0/samples=0` → `WARNING` alto;
   segunda consecutiva → `STOPPED` e a thread sampler sai (sem custo
   de pthread_kill/snapshot pra sempre). Veredito é função pura
   `hp_gs_window_verdict()` (hp_guest_sample.h:283), testada no host.
5. Dump ganha `sig_unblocked/sig_was_blocked/handler_hits`.

Risco EINTR residual: inalterado e já documentado no header
(opt-in, SA_RESTART, idle-skip). Desbloquear SIGUSR1 só nas guest
com sampler ligado é o comportamento que o desenho original já
pressupunha.

## B) Áudio — reserva cheia em colapso sustentado

Evidência: 787 underruns concentrados a FPS 6–11. O wave6 baixa o
alvo efetivo para `target/2` (~85 ms dos ~171 ms) em spike; em
colapso sustentado o produtor guest (Wwise) está faminto pelo mesmo
colapso e não refila mais rápido quando a marca d'água chega — a
reserva menor é o que deixa o sink esvaziar.

Mudança menor defensável, só em `hp_wave6.h` (vale p/ XAudio2 e
WASAPI, que compartilham o gate): fps < 12 (`HP_W6_COLLAPSE_FPS`,
banda do log era 6–11) sustentado por 1 s (`HP_W6_COLLAPSE_MS`) →
para de baixar, alvo cheio até fps voltar a ≥18. Histerese 12–17
nem inicia nem limpa o timer. Hitch transiente (<1 s abaixo de 12)
mantém o wave6 exato. Telemetria `bp_collapse` nos logs de 10 s.
Kill-switches: `HP_AUDIO_LOOKAHEAD_BP=0` restaura alvo cheio sempre
(comportamento pré-wave6 exato); `HP_AUDIO_BP_COLLAPSE=0` restaura o
wave6 exato (A/B isolando só esta exceção); `HP_AUDIO_Q_MULT`
intacto. Sem promessa de FPS: troca deferimento de lookahead por
reserva de áudio enquanto o FPS já colapsou.

## C) Preset de teste CPU4+VRAM1500

Botão toggle em Configurações > Performance (logo após Núcleos de
CPU): **"Preset de teste CPU4+VRAM1500: Ligado/Desligado"**.
Liga: salva `cpu_cores`/`vram_mb` atuais em prefs próprias e escreve
`4`/`1500`. Desliga: restaura os valores salvos exatamente.
Não toca gráficos/resolução/DXVK/driver; defaults provados intactos
(CPU auto/6, VRAM 1800, DXVK 3.2.1+FristOneRR). Com o preset ligado o
rótulo hero vira Personalizado (honesto: VRAM ≠ 1800 quebra o match
do preset Mali). Ciclo manual de VRAM ganhou 1500 (auto→1500→1800→…),
nada removido.

1500 e não 1200: passo de −17% move o pool de streaming sem o
confound de thrash de textura de um corte de −33%.

**Correção necessária descoberta no caminho:** VRAM manual ≠1800
emitia **nenhum** `dxgi.maxDeviceMemory` (10 branches em
android_main.c) — DXVK reportaria o orçamento real ~2,24 GiB e o
teste "VRAM menor" subiria o orçamento do lado DXGI enquanto baixava
só o D3DKMT, invertendo metade do experimento. Agora: auto/1800 =
1800 provado; manual 1024–1799 emite o valor; manual >1800 = sem cap,
exatamente como antes.

## Sugestões do Gemini — veredito item a item

| Sugestão | Veredito | Evidência | Kill-switch / A/B |
|---|---|---|---|
| 1) Spinlock yield (>200k CS, 58k SRW) | **Já existia — não duplicar** | Backoff escalonado com hint `yield` aarch64: `spin_backoff` k32_sync.c:472 + `w64_cpu_relax` cpu64.h:201; cap de spin 32 default ON (`HP_SPIN32` em defaults_on_603, android_main.c:536), depois futex. Contadores `spin cs=acq/futex` (core.c:1551) medem aquisições contenciosas resolvidas no spin vs futex, **não** iterações nem CPU queimada — spin resolvendo = holder rodando, hint é o certo; `sched_yield` desescalonaria e pode piorar latência sem evidência de holder preemptado | A/B já existe: `HP_SPIN32=0` vs 1 via debug.re7recomp.env; olhar razão acq/futex no `[sys]` |
| 2) CPU 4 vs 6 | **Aplicado (preset)** — mecanismo real, não rótulo | pref `cpu_cores` → `W64_NCPU` (Re7Activity.java:366) → `w64_reported_cpus()` k32_misc.c:309 → PEB NumberOfProcessors (core.c:1378) + GetSystemInfo; é disso que o jogo dimensiona o pool de workers. Máscaras de afinidade (HP_TOPO workers 0x3c) são outra coisa e não mudam | Toggle do preset; log `[cpu] reporting 4/8` confirma |
| 3) VRAM 1800→1200/1500 | **Aplicado 1500 (preset) + correção do cap DXGI** | VRAM é teto **reportado**, não cap de alocação real: D3DKMT `re2_vram_budget_bytes()` re2_compat.c:2184 (manual 1024–16384 vence) + `dxgi.maxDeviceMemory`. O pool de streaming dimensiona por ele; **não promete RAM livre** e pode causar thrash — A/B decide. Default 1800 intacto | Toggle do preset; log `3.2.1 VRAM cap: dxgi.maxDeviceMemory=1500` confirma |
| 4) Preset gráfico junto | **Rejeitado (incluir)** | Sessão já era low 960x432; resolução/ResizeBuffers/swapchain são regra dura intocável, e misturar gráfico no preset destruiria o isolamento do A/B (não daria pra atribuir efeito a CPU/VRAM). Preset mexe só nas 2 variáveis em teste | — |
| 5) Prioridade/afinidade áudio | **Já existia / rejeitado mudar** | Mixer nice −16 alcançado no log, ladder verificada + afinidade little+escape em hp_audio_prio.h (kill-switches HP_AUDIO_PRIO/AFFINITY); tempos do mixer poucos ms, gargalo era produtor guest faminto (submit_ovf=0), não o mixer. Mover p/ big competiria com main/present; nice além de −16 sem evidência | A/B já existe via env; correção aplicada foi a de reserva (B) |

## Testes host (rodados)

```
cc -std=c11 -Wall -Wextra -Werror -fsanitize=address,undefined
  test_wave6        PASS (incl. novos: colapso 8fps sustentado mantém
                    alvo cheio, dip transiente mantém wave6,
                    HP_AUDIO_BP_COLLAPSE=0 restaura wave6)
  test_guest_sample PASS (pdata/snapshot/ranges/count + novos verdict
                    e unblock: bloqueia SIGUSR1, raise só pende —
                    reproduz 1.0.25 — desbloqueia, pendente entrega)
  test_audio_prio   PASS
  test_sched        PASS (incl. spin32)
ASAN_OPTIONS=detect_leaks=0 necessário neste ambiente (LSan falha
sob ptrace, pré-existente, não relacionado).
Sintaxe -fsyntax-only: hp_guest_sample.c, core.c, xaudio2.c,
wasapi.c OK (só warnings pré-existentes cpu64.h/xaudio2).
strings.xml 5 locales: XML válido, 547 chaves, paridade total,
sem duplicadas.
python3 tools/audit_clean_tree.py: AUDIT PASS (348 files clean)
TestMaliPreset.java estendido (constantes + matchesTestPreset) mas
NÃO rodado: não há javac/JDK neste host. CI/celular prova.
android_main.c não compila no host (SDL3 ausente); mudança é
mecânica (condição + %d em 10 branches idênticos), revisão confere.
```

Regras duras conferidas: sem toque em ResizeBuffers/resolução/
swapchain/re7.exe; 5 flags black-screen OFF intactas; cache v8;
samplerLodBias/useEarlyDiscard intactos; frame generation off;
nada removido; sem bump (diff de versão no git é o baseline 1.0.25).

## O que só CI/celular prova

- APK compila/link (Java novo, android_main, core) — CI.
- `sig_was_blocked>=1` + `samples>0` + top-30 no log — celular.
- Underruns caem na área pesada com `bp_collapse>0` — celular.
- CPU4+VRAM1500 ajuda, piora ou nada — celular (sem promessa).

## Um teste só pro usuário (uma sessão)

1. Build novo (quando ele mandar subir), preset de teste **Ligado**
   (Configurações > Performance), log de performance **Ligado**
   (liga o medidor), resto igual à sessão 1.0.25 (low 960x432 cap30,
   DXVK 3.2.1 + FristOneRR).
2. Jogar ~10 min incluindo a área pesada/jantar onde o áudio bugou.
3. Mandar o log. Ele prova tudo de uma vez:
   `[guest-sample] selftest ok`, `sig_was_blocked`, `samples>0` +
   top-30; `[cpu] reporting 4/8`; `VRAM cap ...=1500`;
   `bp_collapse>0` e underruns vs os 787; FPS na área pesada vs sessão anterior.
4. Depois desligar o preset de teste (restaura CPU/VRAM anteriores).

Se FPS piorar, o próximo passo isola CPU4 sozinho vs VRAM1500 sozinha
(os toggles manuais já permitem); se melhorar, idem pra saber qual dos dois.

## Revisão (segundo agente, 2026-12-20) — APROVADO COM RESSALVAS

Nada subido/commitado/dispatchado, sem bump. Baseline conferido
(md5s batem com o relatado; diff novo isolado do conteúdo 1.0.25).

### Bloqueador achado e corrigido
- **Preset perdia os valores originais se o usuário mexesse em
  CPU/VRAM com o preset ligado.** O toggle decidia por
  `matchesTestPreset(cpu,vram)`: preset ligado (prev=auto/1800),
  usuário muda CPU p/ 6 → botão mostrava Desligado e o próximo
  toque re-salvava (6,1500) como "anterior", perdendo auto/1800.
  Idem: setar 4/1500 na mão fingia preset ligado e o "desligar"
  restaurava prev velho/ausente por cima da escolha manual.
  Correção em `Launcher.java`: estado explícito
  `PREF_TEST_PRESET_ON` (boolean); ligar salva+escreve 4/1500+flag,
  desligar restaura os salvos+limpa flag, independente de edições
  manuais no meio. `matchesTestPreset` fica só como helper testado
  em TestMaliPreset. Sem javac no host: verificado estaticamente
  (chaves balanceadas, padrão getBoolean/putBoolean igual ao resto
  do arquivo); CI prova a compilação Java.

### Correção de comentário (sem mudança de comportamento)
- "Threads não-guest nunca são tocadas" era impreciso: o mixer
  XAudio2 e workers de thread-pool também chamam
  `w64_thread_attach` (rodam callbacks guest, já eram registrados
  e sinalizados no baseline) e agora também desbloqueiam SIGUSR1
  com o sampler armado — comportamento aceitável e até útil
  (amostra callback guest), mas o comentário em `core.c` e o doc
  em `hp_guest_sample.h` foram corrigidos para dizer isso.
  Threads host puras (render DXVK, SDL) nunca anexam.

### Verificado OK
- Medidor: desbloqueio só com handler instalado (`g_armed` após
  sigaction), só self em attach/main, default OFF e
  `HP_GUEST_SAMPLE=0` vence (env_from_property depois do
  Re7Activity). Autoteste raise() antes de qualquer sinal a guest;
  falha desarma e sai sem sinalizar. Snapshot só após CONFIRMED;
  WARN 1ª janela morta, STOPPED 2ª e a thread sai (sem custo
  contínuo). Contadores sig_unblocked/sig_was_blocked/handler_hits
  consistentes (cumulativos; unblocked conta attaches).
- Áudio: histerese 12/18 sem oscilação de alvo; estado por
  instância (bp local em xaudio2 e wasapi, cada um lê o
  kill-switch no init); `HP_AUDIO_LOOKAHEAD_BP=0` = alvo cheio
  sempre (pré-wave6 exato), `HP_AUDIO_BP_COLLAPSE=0` = wave6
  exato (só state-write invisível a mais), Q_MULT intacto.
  bp_collapse cumulativo como os outros bp_*.
- Preset/VRAM: defaults intactos (VRAM 1800, CPU auto, DXVK
  3.2.1+FristOneRR — diff do MaliPreset é só adição); os 10 sites
  que emitiam cap agora emitem manual 1024–1799, >1800 sem cap
  como antes, auto/1800 = 1800. Branches 1.10.3-async/1.9.2 nunca
  emitiram cap (pré-existente, fora do teste). Strings 5 locales:
  547 chaves, paridade total, sem duplicadas. Nenhum setting
  removido (ciclo VRAM ganhou 1500).
- Regras duras: grep no diff novo = zero toque em
  ResizeBuffers/swapchain/resolução/re7.exe, 5 flags OFF,
  re2jit-v8, samplerLodBias=0.00, useEarlyDiscard=False, frame
  generation off.
- Gemini confere: spin_backoff com yield hint existe
  (k32_sync.c:472, cap 32 default ON via HP_SPIN32), VRAM é teto
  reportado (re2_compat.c:2186, manual 1024–16384), áudio nice
  -16 com ladder/afinidade já existia (hp_audio_prio.h).
- Testes reexecutados (ASan/UBSan, detect_leaks=0):
  test_wave6, test_guest_sample, test_audio_prio, test_sched
  PASS; -fsyntax-only hp_guest_sample.c/core.c/xaudio2.c/wasapi.c
  OK; audit_clean_tree PASS (349). TestMaliPreset sem javac —
  estático apenas.

### Ressalvas não-bloqueantes
- Janela NO_DATA (sent=0) não zera o contador de janelas mortas:
  WARN → NO_DATA → morta = STOP, não é estritamente "2
  consecutivas". E após CONFIRMED o sampler nunca mais para por
  samples=0 (latch) — se a entrega quebrar depois, volta a pagar
  snapshot. Ambos aceitáveis p/ diagnóstico opt-in; log deixa
  visível.
- Timer de colapso não limpa em 12–17 fps (histerese por desenho):
  um dip <12 após longa faixa 12–17 entra em bypass sem esperar
  1 s contínuo <12. Alvo cheio nessa banda é o efeito desejado;
  só a frase "sustentado 1 s" não é estrita nesse caminho.
- STOPPED/selftest-fail desarma mas mantém handler instalado e
  threads já desbloqueadas (sem remetente, inofensivo).
- Thread que anexasse antes do armed (fora a main) nunca
  desbloquearia; na prática só a main existe nesse ponto
  (start roda antes do module_attach). Celular prova via
  sig_was_blocked/samples.

### Só CI/celular prova
- Compilação Java (flag nova) + android_main/core — CI.
- sig_was_blocked>=1, samples>0, top-30 — celular.
- bp_collapse>0 e underruns vs 787; CPU4+VRAM1500 efeito — celular.
