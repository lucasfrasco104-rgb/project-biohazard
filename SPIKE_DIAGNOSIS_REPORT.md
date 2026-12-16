# SPIKE_DIAGNOSIS_REPORT — profiler de spikes de frame (dt/pres)

Branch `exp/frame-spike-profiler` (base `d0bca4c`). Instrumentação **leve e só de log**:
nenhuma mudança de comportamento, resolução, swapchain/`ResizeBuffers` ou `re7.exe`.
Proteções intactas. Sem push/build nesta entrega — validação é o log no celular.

## Pergunta que isto responde

Quando um frame estoura (dt alto entre dois Presents), **onde** o tempo foi?

| Bucket | O que mede | Como |
|---|---|---|
| `cpu` | residual da main thread do guest (lógica/JIT/esperas não medidas) | `dt - gate - pres - pace` |
| `pres` | espera dentro do Present do DXVK (GPU/apresentação/submit) | timestamp ao redor da chamada Present |
| `gate` | espera por pausa/sem surface (`hp_wsi_present_begin`) | timestamp antes/depois do gate |
| `pace` | sono intencional do pacer de fps-cap (não é gargalo) | depois do Present até o fim do pacer |
| `io` | `ReadFile`/`WriteFile` reais (fd não-std): n, ms, MiB | produtores em `runtime/src/k32_file.c` |
| `remote` | `ISteamRemoteStorage` FileRead/Write{,Async,AsyncComplete} (k=0..4) | `runtime/src/steam.c` |
| `mf` | `IMFSourceReader::ReadSample` (decode AMediaCodec ou shim) | wrapper em `runtime/src/re2_compat.c` |
| `pipe` (`gp`+`cp`) | compilação de pipeline gráfica/compute (já existia) | `[stutter]` reaproveitado |
| `susp` | espera de `SuspendThread` cooperativo (já existia) | `[stutter]` reaproveitado |
| `th` / `mem` / `pf` | último estado térmico / memória / prefetch + idade | `[thermal]`/`[memory]`/`[prefetch]` reaproveitados |

## Linhas de log

- `[spike] f<N> dt=..ms pres=..ms sync=.. | cpu=.. gate=.. pace=.. io=n(ms,MiB) remote=n(ms) mf=n(ms) gp=.. cp=.. susp=.. dom=<bucket> th=<status>/hr=<headroom>/cap=<fps>(age=<s>s) mem=trim<n>/low<0|1> pf=<0|1>`
  - Dispara com `dt >= HP_SPIKE_MS` (default **100 ms**, clamp 50–1000; antes era fixo 250 ms).
  - **Rate-limit:** no máximo 1 linha a cada 2 s e 200 por sessão; os suprimidos são
    contados em `spikes=..(suppressed=..)` no resumo — spike nunca vira flood de log.
  - `dom=` é o maior bucket daquele frame (`cpu` aqui já é `cpu_other`, ver ressalvas).
  - Nota: com o profiler ligado, `pres=` passa a ser só o Present (sem o sono do pacer,
    que antes entrava no `pres=`). O `dt=` não muda — parsers existentes seguem válidos.
- `[spike-prof] 150f dt=..ms share% cpu=..(cpu_other=.. io=.. remote=.. mf=..) pres=.. gate=.. pace=.. pipe=.. susp=.. | io=n(MiB) remote=n mf=n | dom45 cpu:n pres:n gate:n io:n remote:n mf:n pipe:n susp:n | spikes=n(hot=n suppressed=n) th_hot=..% pf=..% lowmem=..% th=<status>`
  - Mesma janela de 150 frames do `[stutter]` (que continua igual, ao lado).
  - `share%` = % do dt somado da janela. `dom45` = em quantos frames lentos (dt≥45 ms)
    cada bucket foi o dominante. `th_hot` = % de frames com status térmico ≥ moderate (2);
    `spikes(hot=..)` = spikes que caíram com o aparelho quente.
- `LogSummary.java` lê a última janela `[spike-prof]` e mostra
  `share% cpu/pres/io/remote/mf/pipe` + `dom45=<bucket>` no cabeçalho de diagnóstico.

## Como ler (diagnóstico rápido)

- `pres` domina + `th` alto/headroom alto → GPU/apresentação, provavelmente térmico.
  `pres` domina com aparelho frio → fila do DXVK/PanVK ou sync, não CPU.
- `cpu_other` domina → guest/JIT/lógica; não é IO nem vídeo nem save.
- `io`/`remote` dominam → storage (FUSE) ou save; cruzar com `pf=1` (prefetch rodando)
  e com os MiB da janela.
- `mf` domina → cutscene/decode; fora de cutscene, `mf` alto é suspeito por si só.
- `pipe` domina → compilação de pipeline (cache frio); deve cair na 2ª passada.
- `gate` domina → pausa/background, não é spike de gameplay; ignorar.
- `pace` alto com dt normal → é o cap funcionando, não gargalo.

## Kill-switches / knobs

- `HP_SPIKE_PROF=0` — desliga tudo (produtores nem leem o relógio; volta o `[spike]`
  antigo de 250 ms/cap 50). Default: **ligado**.
- `HP_SPIKE_MS=<ms>` — limiar da linha `[spike]` (50–1000, default 100).
- `HP_STUTTER=0` — desliga só o resumo `[stutter]` (o `[spike-prof]` continua).

## Custo

Produtores: 2 leituras `CLOCK_MONOTONIC` ao redor da chamada medida + 3 adds atômicos
relaxed. Sem alocação, sem lock, sem log no caminho quente; quem loga é a thread do
Present, com rate-limit. Estado térmico/memória/prefetch: escrita atômica no evento.

## Ressalvas honestas (não é prova sozinho)

- `cpu` é **residual**: tudo que não foi medido cai nele (incl. espera em lock/futex,
  JIT compilando na main thread, page fault de mmap). `cpu_other = cpu - io - remote - mf`
  (clamp ≥ 0) aproxima "CPU sem IO/vídeo/save".
- `io`/`remote`/`mf`/`pipe`/`susp` podem rodar em **outra thread** em paralelo ao frame:
  as shares podem somar > 100%. São evidência de correlação forte, não partição exata.
- `pres` inclui submit do DXVK + espera de apresentação; não separa "GPU ocupada" de
  "fila cheia" sem timestamp de GPU.
- `io` cobre só `ReadFile`/`WriteFile`; leitura via mmap/page fault e `CreateFile`
  (abertura/case-insensitive walk) **não** entram — caem em `cpu`.
- `remote`: os métodos "Async" do shim são síncronos por dentro (fwrite/fread na hora),
  então o tempo medido é o custo real no chamador.
- `mf` não reporta bytes (sample NV12/PCM não tem tamanho único útil aqui).
- Térmica/memória/prefetch são **último estado conhecido** com idade (`age=`): correlação,
  não causa. `th=-1`/`mem=trim-1` = nenhum evento ainda na sessão.
- Sem log do celular, nenhum gargalo está provado — isto é o instrumento, não o veredito.

## Fiação (por que vtable, não weak)

No Android o agregador vive no plugin DXVK (`dlopen RTLD_LOCAL`, visibility hidden).
Referência weak a partir da lib principal **liga em NULL** antes do plugin existir.
Por isso os produtores chamam wrappers em `runtime/src/native_call.c` que encaminham
pela vtable `hp_dxvk_backend_t` (campos **anexados ao fim** em `gfx/hp_dxvk_api.h`) e
guardam/repetem o estado (térmica/memória/prefetch) se o evento chegar antes do backend
carregar — o prefetch começa no `SDL_main`, antes do DXVK.

Achado colateral corrigido no mesmo caminho: `susp=` do `[stutter]` sempre leu **0 no
Android** pelo mesmo motivo (`core.c` referenciava `hp_stutter_add_susp` weak). Agora
há definição forte em `native_call.c` encaminhando pela vtable. (`hp_set_fps_cap` em
`android_main.c` tem o mesmo defeito — **não** foi mexido aqui, fora do escopo; fica
registrado para decisão separada.)

## Arquivos

- `runtime/src/hp_spike_prof.h` (novo) — API/categorias/kill-switch compartilhados.
- `gfx/hp_d3d11.cpp` — agregador, split gate/pres/pace/cpu, `[spike]` rate-limited,
  resumo `[spike-prof]` percentual, `dom45`.
- `gfx/hp_dxvk_api.h` — campos anexados à vtable do backend.
- `runtime/src/native_call.c` — wrappers main→plugin + replay de estado + `susp`.
- `runtime/src/k32_file.c`, `runtime/src/steam.c`, `runtime/src/re2_compat.c` — produtores IO/Remote/MF.
- `android/native/android_main.c` — estado térmico/memória (logs `[thermal]`/`[memory]` iguais).
- `android/native/prefetch.c` — flag `pf` ativo/inativo.
- `android/app/src/main/java/ch/plum/re7recomp/LogSummary.java` — parse do resumo.
