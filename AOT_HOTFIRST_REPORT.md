# AOT hot-first — 1.0.20-aot.1/code10092 (local, nada subido)

Branch `exp/aot-compilar-tudo`, sobre 9de2a70 (1.0.19-aot.1/code10091).
Programador; revisão de outro agente pendente. Sem push/dispatch.

## Inspeção do código real (antes de implementar)

- `ShaderWarmup.java`: inventário/backup/restore dos caches DXVK por
  backend (`dxvk*_cache`), thread de fundo do launcher, toggle em
  Performance. Não compila nada.
- Compilação de pipelines/shaders: interna ao DXVK (workers de state
  cache/compiler threads, `dxvk.numCompilerThreads` default 3 desde
  6.0.4, conf gerado em `android/native/android_main.c`). **Não há
  nenhum ponto de controle nosso sobre a ordem**: nenhuma chave de
  dxvk.conf, env ou API expõe prioridade, e os arquivos de cache são
  blobs opacos por backend — não existe timestamp/draw_count por
  shader legível nem reordenável por nós (formato interno, difere
  entre os backends empacotados). Reordenar entradas dentro do blob
  seria inventar formato: recusado.
- Processo: o jogo já roda isolado em `:game`
  (`AndroidManifest.xml`); o launcher roda no processo principal.

## O que entrou de verdade (hot-first no que controlamos)

Granularidade real = arquivo de cache inteiro, não shader individual:

1. **Metadados de uso** em `user/shader_warmup_hotfirst.txt` (atômico
   tmp+rename): por arquivo, `first_seen`, `last_seen`, `last_changed`
   (epoch ms), contador `changes` (passes em que o SHA-256 mudou =
   combinações novas gravadas jogando), tamanho e SHA. Arquivo que
   muda sempre = backend em uso ativo: é o nosso sinal "hot" real, no
   lugar do draw_count por shader que não temos. Entradas de arquivos
   sumidos sobrevivem 90 dias; teto de 512 entradas; estado corrompido
   só reseta o ranking, nunca afeta backup/restore.
2. **Preservação hot-first**: restore de primários faltando/vazios roda
   antes de tudo (inalterado); depois hash+backup na ordem do ranking
   do passe anterior (mais recentemente mudado → mais mudanças →
   maior). Se o passe for interrompido (morte do processo, PLAY
   imediato), os caches mais usados já estão preservados e lidos.
3. **Inventário hot-first**: `shader_warmup_inventory.txt` agora lista
   `rank=…` + metadados nessa ordem; log `[shader-warmup]` ganha
   `hottest=<dir/arquivo> changes=N` e diz explicitamente que a ordem
   de compilação é interna ao DXVK.
4. Caption do toggle atualizada nas 5 línguas ("caches mais usados
   primeiro"), mantendo "não promete mais FPS". Nenhuma string nova:
   paridade x5, 544 chaves.
5. `tools/TestShaderWarmup.java` + stub de host
   `tools/android_log_stub/android/util/Log.java` (só teste, fora do
   APK): seed, mudança sobe no ranking, sem recontagem, restore,
   estado corrompido tolerado.
6. Bump único **1.0.20-aot.1/code10092** (10090/10091 não reusados).

Isto **não** é compilação hot-first e não promete FPS nem menos
stutter: é prioridade de preservação/inventário dos caches gravados.
A pré-compilação na abertura seguinte continua sendo a do DXVK, na
ordem dele.

## Recusado e por quê

- **Hot-first de compilação (timestamp + draw_count por shader)**:
  sem ponto de controle (acima). Só seria possível com fork/patch do
  DXVK em todos os backends — fora do escopo seguro, risco alto no
  Mali/PanVK, ganho não provado.
- **Processo isolado `:shader_compiler`**: recusado nesta build.
  (a) O warmup Java não compila nem carrega PanVK — isolar ele não
  protege de crash de driver nenhum. (b) Quem compila é o DXVK dentro
  do `:game`, amarrado ao VkDevice e ao pipeline cache; um processo
  compilador separado precisaria do próprio device/driver carregado
  (mais RAM, não menos), escreveria nos mesmos arquivos de cache
  (contenção/corrupção com o jogo) e não tem como "replayar" o state
  cache do DXVK por fora. (c) Crash PanVK/Kraid durante a compilação
  em gameplay derruba o `:game` de qualquer forma. Design futuro, se
  um dia: só faria sentido com DXVK forkado expondo um modo
  headless de pré-compilação com cache próprio e merge seguro —
  projeto próprio, com teste no aparelho, não um toggle.
- **GPL / extended dynamic state no Mali**: não tocado.
  `gplAsyncCache=False` e GPL off no Mali seguem como estão
  (quebra conhecida); nenhuma linha de conf alterada.
- **Controle térmico 2 threads**: já existe equivalente
  (`numCompilerThreads` configurável, default 3; toggle térmico
  adaptativo opt-in). Nada a adicionar sem medição no aparelho.

## Regras duras

Diff não toca nenhuma linha de: 5 flags OFF
(`W64_JIT_DEEP`, `W64_JIT_DIRECT_LINK`, `HP_NEON_COPY`,
`HP_DIRCACHE`, `HP_IO_CACHE`), cache `re2jit-v8`,
`samplerLodBias=0.00`, `useEarlyDiscard=False`, padrão DXVK
3.2.1+FristOneRR / fallback 2.6.9+faux123 rc17, ResizeBuffers/
resolução/swapchain/`re7.exe`, GPL Mali, visual amarelo slim/42
configs/só música, chave fixa AOT separada, updater só `-aot-`.
Nada removido (backup/restore idênticos; só ordem + metadados).

## Validações

- `python3 tools/audit_clean_tree.py` → AUDIT PASS (331 arquivos).
- `git diff --check` → OK.
- Paridade de strings x5 → PASS (544 chaves, conjuntos idênticos).
- Simulação Python da lógica de ranking/contagem (espelho do
  algoritmo): PASS. **Sem JDK neste host**: `TestShaderWarmup.java`
  não foi compilado aqui — compilação Java é prova do CI/revisor,
  não afirmada. Comando de host documentado no cabeçalho do teste.
- Grep do diff pelas regras duras: nenhuma linha tocada.

## Ressalvas

- Primeira observação de um arquivo semeia a baseline
  (`changes=0`, `last_changed`=agora): a idade real anterior é
  desconhecida; o ranking fica honesto a partir do 2º passe com
  mudança. Empate inicial resolve por tamanho.
- `changes` conta passes com mudança, não sessões nem draws: dois
  passes no mesmo dia após jogar contam o que mudou entre eles
  (throttle de 60 s do launcher já existia).
- Ganho esperado: nenhum de FPS. Valor real = diagnóstico (qual
  backend/cache está quente, provado em log) e preservação
  prioritária se o passe for cortado. Se o revisor/Eai acharem que
  não vale uma build, o bump pode ser reaproveitado só com nova
  mudança real — nunca reusar code10092 depois de subir.
