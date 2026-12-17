# Dynprio fix — demote de workers OFF por padrão

## Evidência (log 0.5.22, celular)
- `state=demote reason=slow_frame changed=25`, `demoted_total_ms=44080`.
- FPS 20 → 5.6–8.1, `cpu_other=80.2%`.
- Mecanismo: game-main faz spin/wait síncrono nos workers RE Engine no
  fim do frame; rebaixar os workers (nice até 12) é inversão de
  prioridade — a thread crítica espera justamente quem foi rebaixado.
- Hipótese forte pelo log; prova é o teste no celular. Sem promessa de FPS.

## Antes
- `HP_DYNPRIO` unset = demote ON: após 1800 presents + <20 fps por ≥3 s,
  workers guest (CreateThread, base nice ≥ 0) demovidos +5 (cap nice 12),
  restore em recuperação/pausa/relief de 12 s.
- `HP_DYNPRIO=0` = registry desligado (comportamento pré-wave2).

## Depois
- **Default (unset/vazio) = protect-only, demote OFF**: nenhum worker é
  rebaixado, em nenhum fps. Não há evidência de worker guest
  não-crítico (o registry inteiro são workers RE Engine), então nenhum
  subconjunto continua demovido.
- Mantido o defensável: registry de workers, apply/restore exato do
  base nice (spawn desfaz nice herdado; `SetThreadPriority` do guest
  vale na hora), marcação protected de game-main/present-submit, e a
  afinidade `pref=big` dessas duas threads (`w64_thread_affinity_pref`
  em `core.c`, separada do dynprio, intocada).
- **Restore imediato**: cada `w64_dynprio_note` (~2 s) varre o registry
  e restaura na hora qualquer entrada com `applied_nice != base_nice`
  (apply falho/anterior, nice herdado); falha mantém o valor stale e a
  próxima nota retenta; `ESRCH` descarta a entrada. Spawn/protect/
  SetThreadPriority também aplicam sempre o base no modo default.
- Threads DXVK/JIT-precompile/audio-mixer nunca foram tocadas e
  continuam não sendo.

## Kill-switch / bisect
- `HP_DYNPRIO=1` (ou qualquer não-zero): reativa a máquina de demote
  antiga, só para bisect/A-B. `HP_DYNPRIO_DELTA` continua valendo aí.
- `HP_DYNPRIO=0`: desliga o registry inteiro (pré-wave2 exato).
- Via `debug.re7recomp.env` como os demais `HP_*` (env lida 1x no boot;
  trocar exige reiniciar o processo — no processo novo nenhuma thread
  nasce demovida e o spawn aplica o base).

## Log esperado (default)
```
[dynprio] protected role=game-main ktid=... demote=off
[dynprio] protected role=present-submit ktid=... demote=off
[dynprio] demote=off workers protegidos workers=N protected=N restored=0 failed=0 (HP_DYNPRIO=1 reativa demote p/ bisect, =0 desliga registry)
```
Nunca deve aparecer `state=demote` no default. Se algum restore-sweep
corrigir algo: `[dynprio] demote=off restore-sweep ... restored=N`.

## Arquivos
- `runtime/src/hp_wave2.h` — `hp_dynp_parse_mode()` puro + modos
  OFF/PROTECT/DEMOTE; máquina de demote intacta (só roda no bisect).
- `runtime/src/k32_sync.c` — cfg tri-state, `dynp_applied_for_locked`
  sempre base fora do modo demote, sweep de restore + logs no note.
- `runtime/src/w64.h`, `android/native/android_main.c` — comentários.
- `tools/test_wave2.c` — testes do parse de modo.

## Não tocado
ResizeBuffers/swapchain/resolução, `re7.exe`, `samplerLodBias=0.00`,
`useEarlyDiscard=False`, GPL off, VRAM 1800, suspeitas tela-preta OFF
(JIT-deep/direct-link/NEON/IO cache), afinidade pref=big.

## Riscos
- Se algum worker fosse de fato fundo não-crítico, perde-se o headroom
  teórico dele — sem evidência disso; o log mostra o contrário.
- Registry continua aplicando base nice no spawn (desfaz herança):
  já era assim com dynprio on; `HP_DYNPRIO=0` volta à herança exata.
- Modo demote (`=1`) mantém o comportamento antigo integral, inclusive
  o risco conhecido — usar só em bisect curto.
