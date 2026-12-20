# Guest sampler por função + UAV warn-once — local, nada subido

Branch `exp/aot-compilar-tudo`, sobre `8bd4cab` (1.0.24-aot.1/code10096 já
despachado). **Sem bump de versão, sem commit, sem push/dispatch** (ordem da
tarefa; quem subir bumpa versionName/versionCode como sempre). Programador;
revisão de outro agente pendente. Working tree também tinha
`.github/workflows/build-lazy-apk.yml` modificado **antes** desta tarefa —
não foi tocado aqui.

Regras duras intactas (verificado por grep no diff): sem
ResizeBuffers/resolução/swapchain, sem patch em re7.exe, 5 flags OFF
intocadas, cache `re2jit-v8` intocado (nenhum byte de código JIT muda),
`samplerLodBias=0.00`/`useEarlyDiscard=False` intocados, default
3.2.1+FristOneRR e fallback 2.6.9+faux123 intocados, nada removido, outros
13 backends DXVK intocados.

## Achado que mudou o desenho (leia antes de revisar)

**Não existe API segura pra ler o RIP guest atual de outra thread.**
`CPU.rip` (core.c) e `SeCpu.rip` (w64_jit.c) só são atualizados em
fronteira de chamada externa (`se_dispatch_bridge`/`dispatch` gravam o
endereço de retorno do chamador); durante execução JIT pura ficam velhos.
O profiler existente `W64_PROF` amostra esse chamador velho a 250 Hz — e
no lazy JIT o `func_of()` dele usa tabela de dispatch vazia
(`modules_lazy.c` ndisp=0), ou seja loga endereço cru, sem mapear função.
Amostrar `c->rip` a 1 kHz daria top-30 **enviesado** (funções que chamam
HLE/DXVK), não onde o tempo vai.

O RIP guest verdadeiro só sai do PC host. Já existia
`w64_jit_lookup_host_pc` (arena.rs, "signal-handler safe"), mas ele varre
os 524.288 slots a cada chamada — caro demais por amostra. Solução
implementada: amostragem por sinal + snapshot do mapa de código.

## Tarefa 1 — Medidor por função (`HP_GUEST_SAMPLE`)

Como funciona:

1. Thread sampler (preferência núcleo pequeno) manda `SIGUSR1` a cada
   ~1 ms pra cada thread guest registrada, **pulando** quem está estacionado
   em import idle conhecido (WaitFor*/Sleep/etc, mesma lista do `[prof]`),
   pra não acordar waiter. Kills sob `g_slot_mu` (pthread_t não expira nem
   é reusado entre leitura e kill).
2. Handler lê o PC host do `ucontext` (aarch64 `pc`, x86_64 `REG_RIP`),
   mapeia PC → VA guest pelo snapshot ordenado do mapa JIT (busca binária
   predecessor, teto 1 MiB igual ao `lookup_host_pc`), depois VA → função
   dona pela `.pdata` do exe (busca binária nos intervalos, mesma tabela
   do `RtlLookupFunctionEntry`; 270.706 funções). Agrega por início da
   função. PC fora do JIT é classificado por faixa executável de
   `/proc/self/maps`: `host_dxvk`, `host_driver`, `host_libc`,
   `host_main`, `host_other` — isso separa o `cpu_other` em guest vs
   DXVK/driver/libc dentro das threads guest.
3. Snapshot do mapa JIT é reconstruído 1× por janela via export novo
   `w64_jit_snapshot_code_map` (arena.rs/lib.rs, leitura relaxed lock-free;
   custo logado como `snap_ms`). Arrays publicados são double-buffered;
   handler só lê array imutável.
4. Dump a cada **150 presents** (mesma cadência do `[spike-prof]`, via
   `hp_present_count()`; fallback 30 s se presents travarem): 1 linha
   resumo + top-30.

Formato do log:

```
[guest-sample] 150f dt=7500ms samples=N sent=N skipped_idle=N | guest=.. host_dxvk=.. host_driver=.. host_libc=.. host_main=.. host_other=.. no_index=.. | main_samples=N main_guest=.. main_host_dxvk=.. main_host_libc=.. | snap=N snap_ms=N dropped=N nopdata=N
[guest-sample] top01 0x140xxxxxx size=NNNN n=N pct=.. pct_guest=.. main_n=N
```

`pct` = % das amostras ativas (sinais enviados a threads não-idle);
`pct_guest` = % dentro do tempo guest; `main_n` = amostras da thread
principal (a que roda o entry). Endereço é VA guest (imageBase
0x140000000) — direto pro Ghidra.

Kill-switch/default (decisão): **default OFF, opt-in**. Só liga com
`HP_GUEST_SAMPLE=1` exato. O toggle existente de perf log do launcher
(`perf_log`, mesmo do `W64_PROF`) seta `HP_GUEST_SAMPLE=1/0` no
Re7Activity; `debug.re7recomp.env HP_GUEST_SAMPLE=0` sempre vence
(env_from_property sobrescreve depois). `HP_GUEST_SAMPLE_MS=1..16`
muda o período pra A/B de overhead. Off = sem handler, sem thread,
custo zero (só 1 getenv no start e campos extras no registro de thread).
Motivo do opt-in: sinal interrompe thread do jogo; mesmo com
SA_RESTART e pulando idle, existe janela de corrida onde a thread entra
numa espera entre o check e a entrega e vê EINTR (bionic re-espera, mas
não é provado neste jogo). Se SIGUSR1 já tiver handler no start, o
sampler **recusa** instalar e loga. Build de teste não justifica risco
default-on; o toggle já existe e o Eai conhece.

Overhead estimado (não medido no celular): 1 kHz × threads ativas
(ex.: 15) = 15 mil sinais/s; handler ~buscas binárias + atômicas
(microssegundos) → ordem de poucos % de um núcleo agregado, espalhado
nas threads interrompidas — pode contaminar a própria medição de FPS.
Snapshot+janela: varredura 524k slots + qsort ~270k no núcleo pequeno,
`snap_ms` no log mostra o custo real. Memória opt-in: ~17 MiB
(2 buffers de snapshot 8 MiB + tabelas). Se o A/B mostrar dt pior com
sampler ligado, rodar `HP_GUEST_SAMPLE_MS=4` e comparar estabilidade
dos shares.

Limitações honestas:

- Thread de render do DXVK **não** é thread guest e não é amostrada;
  DXVK aparece só quando thread guest está dentro de chamada COM
  (`host_dxvk`). O `cpu_other` do spike-prof inclui render thread —
  os dois números não fecham 100% entre si, e isso é esperado.
- Funções no fallback map do JIT (fora dos slots) não entram no
  snapshot — mesmo ponto cego do `lookup_host_pc` existente; caem em
  `host_other`.
- PC a <1 MiB depois do fim do código JIT pode ser classificado guest
  por engano (teto herdado do lookup existente).
- `perf_log` liga também o `W64_PROF` 250 Hz junto; pra isolar,
  `debug.re7recomp.env W64_PROF=0` (propriedade vence o Java).
- Amostra perdida na virada de janela é possível (grace 3 ms);
  visível como `sent != samples`.

Arquivos: `runtime/src/hp_guest_sample.h` (lógica pura testável),
`runtime/src/hp_guest_sample.c` (handler/thread/dump, entra pelo GLOB
do CMake e do build host), `runtime/src/core.c` (registro ganha
pthread_t/host_tid/is_main, `w64_guest_sample_signal_all`,
`hp_guest_sample_start()` no `w64_run_entry`), `jit/src/arena.rs` +
`jit/src/lib.rs` (export snapshot), `Re7Activity.java` (env pelo
toggle), `tools/test_guest_sample.c`.

## Tarefa 2 — Calar spam UAV (`prepare_321.py` passo 18)

Warning `UAV format N has non-identity swizzle...` em
`src/d3d11/d3d11_view_uav.cpp` (nome real do arquivo; a tarefa dizia
`d3d11_uav.cpp`) vira warn-uma-vez por formato: bitmask atômico
`fetch_or`, formato <64 (26 = R11G11B10_FLOAT coberto); formato >=64
mantém comportamento upstream exato (warn sempre, sem shift fora de
faixa). Kill-switch `HP_DXVK_UAV_WARN_ONCE=0` volta ao upstream
(env lido 1× e cacheado; default warn-once ligado). Só o warning é
gateado — criação da view e swizzle intocados. Só DXVK 3.2.1; outros
13 prepare intocados. Âncoras exatas: se moverem, prepare falha alto
(padrão existente). Teste: `tools/test_uav_warn_once.py` extrai
helper/âncoras do próprio prepare via AST e compila/testa o helper.

## Testes executados (host) e resultados

- `tools/test_guest_sample.c` (ASan/UBSan): **PASS** — .pdata (bordas,
  gaps, degenerado, vazio), snapshot (predecessor, teto), ranges,
  contagem atômica concorrente 8 threads (hot key 80.000 exatas,
  main 10.000), tabela cheia dropa sem corromper.
- Smoke de integração em /tmp (handler+sinal+dump reais, função quente
  falsa, .pdata falsa): **PASS** — 1.492/1.500 amostras na janela,
  `guest=100.0`, top01 com VA/size/main_n corretos, 2 janelas seguidas.
- `tools/test_uav_warn_once.py`: **PASS** — âncoras 1× na fonte 3.1.1
  local, bitmask (26/0/63 uma vez, >=64 sempre, 0xFFFFFFFF sem UB),
  kill-switch =0 warn sempre.
- `prepare_321.py` dry-run contra fonte 3.1.1 local (stub de
  glslangValidator em /tmp, fora da árvore): **PASS** antes e depois do
  passo 18; TU patcheado `d3d11_view_uav.cpp` compila syntax-only com
  defines/includes do CMakeLists_321.
- `core.c` + `hp_guest_sample.c` syntax-only host com
  `-Werror=implicit-function-declaration`: **PASS** (1 warning
  pré-existente em cpu64.h).
- `python3 tools/audit_clean_tree.py`: **PASS (344 files)**.

## O que só CI/celular prova

- Âncoras do passo 18 contra a fonte **3.2.1 real** (local só há 3.1.1;
  prepare falha alto no CI se algo moveu — fail-safe, sem APK quebrado).
- Compilação Rust do export novo (sem cargo neste host; revisão manual
  de tipos/campos feita) e link do APK inteiro.
- Handler SIGUSR1 no Android/bionic com PanVK/DXVK reais: sem hang,
  sem crash, sem EINTR visível; custo real (`snap_ms`, dt com/sem).
- Se os shares batem com a realidade (top funções plausíveis vs
  cpu_other do spike-prof na mesma janela).

## Como ler e critério A/B no celular

1. Ligar perf log no launcher, jogar a cena pesada de sempre (save do
   stress), pegar o log. Conferir `[guest-sample] on ...` no início.
2. Janelas com `guest=` alto + top01..05 concentrados = função(ões)
   pra descompilar no Ghidra pelo VA. `host_dxvk` alto = custo em
   chamada COM na thread guest. `main_guest` separa thread principal
   dos workers.
3. A/B de validade: mesma cena, sampler ligado vs desligado — dt do
   `[spike-prof]` não pode piorar de forma clara nem surgir hang/crash
   novo; se piorar, repetir com `HP_GUEST_SAMPLE_MS=4` e só confiar
   nos shares se forem parecidos entre 1 ms e 4 ms.
4. Etapa 2 (atacar função) só com share provado; sucesso = share da
   função cai **e** dt mediano cai na mesma cena/save, com imagem.
   Nenhuma promessa de FPS nesta etapa — é medição.
5. UAV: log da mesma sessão deve ter no máximo 1 linha
   `UAV format 26...` (antes: 1.632). Com
   `HP_DXVK_UAV_WARN_ONCE=0` volta o spam (prova do kill-switch).
