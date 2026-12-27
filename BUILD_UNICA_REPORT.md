# BUILD ÚNICA — 1.0.36-aot.1 / code 10108 (local, NÃO subir sem "sobe")

Data: 2026-12-27. Ordens do Eai: "Coloca a 3.7 então como teste" +
"corrija o kfail se ele ainda existir nela" + "Faz tudo pra gente
testar em uma única build. E tbm corrige essa questão do tempo" +
"Então faça tudo em uma única build" + "faça na calma 1 por vez".
Versão bumpada para **1.0.36-aot.1 / code 10108** (o código mudou
de forma relevante em relação ao commit empurrado; número nunca
reutilizado). Nada subiu. Sem promessa de FPS em nenhum item;
critério do ms respeitado: desempenho novo entra desligado/opt-in
ou já existia provado, nada de pilha ligada por padrão.

Conta rápida: **feito** = itens 1, 2, 3 (infra), 5 (parte fora do
workflow) e técnicas 1/3/4/7/8 (já existiam, verificadas);
**gated** = técnica 2 (parcial), 6 (parcial), 4 (.pak);
**faltando com motivo** = técnica 5 (flag proibida) e as partes
de workflow do item 5 (edição exata documentada abaixo).

---

## Item 1 — Driver FristOneRR v3.7.0 teste + kfail — FEITO

Detalhe completo em `DRIVER_370_TESTE.md`. Resumo: opção explícita
"PanVK FristOneRR v3.7.0 (TESTE, sem compilador Kraid)" no
seletor, padrão continua DXVK 3.2.1 + v4.0.1, fallback rc17,
SHA256 do zip oficial conferido antes de embutir
(`6e9129a3...2409c5`), licença MIT junto, cache Mesa separado
(`mesa_cache_frist370`) com a correção da ressalva do revisor
(fallback não escreve na pasta do teste). kfail470 **não existe**
no 3.7.0 (sem Kraid no binário; evidência no relatório do driver)
e o remapeamento R11G11B10→RGBA16F continua ativo para ele.

**Ativar:** aba **Driver e controles** → tocar **"Driver Vulkan:
..."** até o rótulo do 3.7.0 (8 toques a partir do Auto) → manter
DXVK 3.2.1 → reabrir o jogo. Voltar: tocar até **Auto**.
**Observar:** imagem de verdade, log sem `kfail470`/`Kraid`,
fps/ms no trecho pesado da segunda abertura em diante vs v4.0.1.

## Item 2 — Perfil leve interno do jogo — FEITO (ligado por padrão, reversível)

Botão **"Perfil leve do jogo: Ligado/Desligado"** na página de
gráficos das configurações, **ligado por padrão nesta build**.
Ligado, o `seed_re7_config` grava o `re7_config.ini` com o
conjunto leve usando só chaves/valores já verificados no seed (os
valores do preset baixo do próprio jogo): AO `NONE`, SSSS/SSR
`OFF`, Bloom/LensFlare/DepthOfField `false`, Shadow/Texture/Mesh
`LOW`, Sampler `Anisotropic2`; MotionBlur/Chromatic/
DynamicShadow já eram off e TransparentBuffer já era `NONE` em
todo preset. AA só cai para `FXAA` no modo Normal; no Interlaced
o TAA fica (checkerboard precisa). **Não mexe** em resolução,
ImageQualityRate, RenderingMethod, ResizeBuffers/swapchain,
samplerLodBias/useEarlyDiscard (são do DXVK) nem no `re7.exe`.
Chaves sem verificação no RE7 (FilmGrain, LensDistortion,
ContactShadows, Particle, volumétrico) ficaram fora de propósito.
A flag entra na assinatura da config: alternar regrava na próxima
abertura; desligar regrava a config do preset (ajustes gráficos
feitos dentro do jogo não são preservados, igual a trocar de
preset — a legenda do botão avisa). Log:
`[android] light_profile=1 ...`.

**Ativar/desativar:** configurações → **"Perfil leve do jogo"**
(um toque alterna) → reabrir o jogo.
**Observar:** imagem (textura/mesh no baixo pode borrar/popar —
se incomodar, desligar e comparar), fps/ms no trecho pesado com
ligado vs desligado, mesmo driver/DXVK nos dois lados.

## Item 3 — Troca de shader leve — INFRA FEITA, DESLIGADA; candidato GATED

Botão **"Troca de shader leve (teste): Desligado"** na página de
desempenho, **desligado por padrão**. Honestidade: **não há
candidato seguro identificável sem o celular** — não existe
evidência de tempo de GPU por shader nomeando um shader caro com
substituto seguro, e inventar substituição arrisca a imagem.
Então entrou a infraestrutura completa e desligada: pref → env
`HP_SHADER_LIGHT_SWAP` → registro de candidatos (vazio) + log
`[shader-light] swap=off candidates=0`. Ligar hoje é no-op
logado, imagem idêntica. **O que falta:** um log do celular com
hash do shader caro + custo medido; aí o candidato entra atrás
deste mesmo botão numa build seguinte, isolado e desligado.

**Ativar:** não precisa neste teste (não faz nada ainda); se
ligar, o log confirma `candidates=0`.

## Item 4 — Mod .pak de desempenho nosso — GATED (não inventado)

**Não entrou pacote**, com motivo concreto: a árvore não tem
escritor/formato de `.pak` do RE Engine nem os arquivos do jogo
dele aqui, e os itens de desempenho seguros que conhecemos já
são cobertos pela config do item 2 (sem precisar de pak). Criar
um `.pak` às cegas seria inventar pacote — recusado. O caminho
existente continua: importar `.pak` de terceiros pela aba
Cheats & Mods (ModManager, com teto de espaço e rollback).
**O que falta para um pak nosso:** os arquivos do jogo dele aqui
(ou um pak de referência) + um item medido que a config não
cobre; aí sim, pequeno e controlado.

## Item 5 — Tempo (build 30–46 min + carregamento) — PARCIAL FEITO + workflow documentado

### Causas achadas no workflow (`.github/workflows/build-lazy-apk.yml`)

1. **Imagem Docker reconstruída do zero toda run**: o runner é
   efêmero e `build.sh` faz `docker build` (apt + rustup + SDK/
   NDK ~GBs) sem cache de camada. Provável maior fatia fixa.
2. **Saves de cache com chave única por run** (Gradle/Cargo/
   ccache/JIT): toda run faz upload completo dos caches depois
   do artifact — a run só termina quando os saves terminam.
3. **Cache integrado de 283 MB** baixado do Drive, descompactado
   e recompactado toda run (por desenho "nunca cacheado").
4. **14 backends DXVK** compilados por build; com ccache quente
   é rápido, com cache frio (branch nova — cache é escopado por
   branch) é a compilação inteira. `-j14` fixo num runner de
   4 vCPU ainda thrasha memória nos misses.
5. **`cargo test --lib`** no host + `cargo build` Android na
   mesma run sequencial (alvos diferentes, sem reuso).

### Corrigido já nesta build (fora do workflow)

- `tools/build_android_so.sh`: jobs padrão `nproc+2` (teto 16),
  não mais `-j14` fixo; `JOBS` explícito continua vencendo.
- Gradle build cache ligado (`org.gradle.caching=true` +
  `--build-cache`), guardado no `work/gradle` que o CI já
  persiste: trabalho Java/recursos inalterado é reusado.
  Assinatura e conteúdo do APK intactos.

### Edições exatas de workflow necessárias (não forçadas: push comum não tem permissão `workflows`)

Aplicar pelo navegador (fast mode) ou com token com escopo
`workflow`, uma por vez, medindo a run seguinte:

1. Cache da imagem Docker — antes do passo de build:
   ```yaml
   - uses: docker/setup-buildx-action@v3
   - uses: docker/build-push-action@v6
     with:
       context: docker
       file: docker/Dockerfile
       tags: re2recomp-build:1
       load: true
       cache-from: type=gha
       cache-to: type=gha,mode=max
   ```
   (`build.sh` já pula o `docker build` se a imagem existir.)
2. Chaves de cache por conteúdo, não por run — trocar
   `-${{ github.run_id }}-${{ github.run_attempt }}` por hash
   (ex.: Gradle `hashFiles('android/**/*.gradle*','android/gradle/**')`,
   Cargo `hashFiles('jit/Cargo.lock')`, ccache
   `hashFiles('docker/Dockerfile','gfx/dxvk/prepare_*.py')`),
   mantendo `restore-keys` por prefixo: em hit exato o save é
   pulado em vez de re-upload completo.
3. Cache integrado: `actions/cache` em
   `android/app/src/main/assets/re7_mali_cache.zip` com chave
   fixa versionada (`integrated-cache-v1-<id-do-arquivo-drive>`)
   e o passo de download/normalização com
   `if: steps.<id>.outputs.cache-hit != 'true'`.
4. `cargo test` em job próprio paralelo (`jit-tests`), com o job
   do APK em `needs: jit-tests` só se quiser bloquear; sem
   `needs`, o tempo total vira o maior dos dois.
5. `concurrency: { group: build-${{ github.ref }},
   cancel-in-progress: true }` para dispatch repetido não
   enfileirar build velha (não aplicar a push de tag de release).

Sem promessa de tempo: o ganho real só a próxima run mede, e
cache frio (branch nova/Dockerfile mudado) continua lento.

### Carregamento do jogo

O que o código controla já está feito: prefetch de caches,
pré-extração dos drivers em segundo plano, warmup de shader.
A demora deliberada é a **pré-compilação JIT com espera**
(semeada ligada na variante AOT): botão **"Esperar
pré-compilação completa"** nas configurações — desligar entra
antes, trocando espera por engasgo de compilação em jogo.
Primeira abertura com o 3.7.0 também compila shader do zero no
cache separado dele. Medir carregamento/FPS da segunda abertura
em diante.

---

## Técnicas de dev (1–8), uma por vez

Check de evidência: `tools/test_tecnicas.py` (ALL OK).

1. **Zero alocação no caminho quente da fronteira — JÁ EXISTIA.**
   `native_call.c`/`hp_boundary.h` não têm nenhuma chamada de
   alocação; caches são estáticos/TLS. (O único `new` vizinho é
   por criação de recurso D3D11, não por chamada/frame; pool
   ali mexeria em lifetime sem medição — não forçado.)
2. **Dado quente/frio — PARCIAL, resto GATED.** Já existe:
   entradas JIT grandes alinhadas em linha de cache, campos
   quentes dos objetos de sincronização isolados. Separar as
   estruturas de bloco/chamada do JIT por completo é mudança de
   layout sem medição de ms e sem como ligar/desligar sozinho —
   não entra às cegas (lição da 10105).
3. **Falso compartilhamento — JÁ EXISTIA.** Contadores wave12 e
   locks CS/SRW um por linha de cache com static-assert;
   contadores do superlog têm batch TLS opt-in (`HP_SL_BATCH=1`,
   só telemetria). Nada duplicado.
4. **Caminho sem trava — JÁ EXISTIA.** L1 de kinds atômico sem
   trava, dedup com trylock opt-in desligado por padrão
   (`HP_COM_DEDUP_TRYLOCK=1`, item M1 da 10107), event-fast
   atômico. Semântica do guest intacta.
5. **Encadeamento de blocos — FALTANDO, motivo concreto.** É o
   direct-link, que só existe atrás de `W64_JIT_DEEP` +
   `W64_JIT_DIRECT_LINK`, flags **proibidas** de tela preta.
   Não foi reativado nem renomeado; continua desligado. Só volta
   com ordem explícita dele para bisect isolado.
6. **Registradores guest residentes — PARCIAL, resto GATED.**
   Dentro de uma função compilada o Cranelift já mantém valores
   em registradores host (SSA) e o reload pós-chamada é seletivo
   (só o que o callee pode ter sujado). Fixar registradores
   guest entre blocos é reescrita do lowering — sem medição e
   sem toggle isolável, não entra nesta build.
7. **Flags preguiçosas — PARCIAL JÁ EXISTIA.** Fusão
   CMP/TEST+Jcc/CMOV/SETcc sem materializar RFLAGS é o padrão;
   produtores aritméticos estendidos ficam atrás de
   `W64_JIT_DEEP` (proibida, desligada). Lazy-flags completo é
   reescrita — gated pelo mesmo motivo do item 6.
8. **Caminho rápido de memória guest — JÁ EXISTIA.** Acesso
   inline identity-mapped para larguras 1/2/4/8 (incl. RMW
   atômico nativo); caso raro cai no helper lento.

Nenhuma técnica nova foi ligada por padrão nesta build; as que
já existiam continuam como estavam, as gated/faltando têm motivo
concreto acima. Hard rules intactas: 5 flags de tela preta OFF,
cache `re2jit-v8`, samplerLodBias=0.00, useEarlyDiscard=False,
sem ResizeBuffers/resolução/swapchain, sem patch no `re7.exe`,
TSO opt-in desligado, padrão DXVK 3.2.1 + FristOneRR v4.0.1,
cheats `writes=off`, nada removido.

## Como testar tudo numa sessão (ordem sugerida, um por vez)

1. Instalar a 1.0.36-aot.1 (code 10108) por cima; conferir a
   versão na tela inicial.
2. Abrir o jogo como está (perfil leve já ligado, driver Auto):
   imagem ok? fps/ms no trecho pesado = base nova.
3. Desligar **"Perfil leve do jogo"**, reabrir, mesmo trecho:
   diferença do item 2 isolada. Religar se valer.
4. Trocar o driver para o **3.7.0 (TESTE)**, reabrir duas vezes
   (primeira compila cache), mesmo trecho: diferença do item 1
   isolada, log sem kfail.
5. Voltar o driver para **Auto** ao terminar. Shader leve e
   .pak não têm o que testar ainda (gated, acima).

## Testes locais

`tools/test_driver370.py` ALL OK; `tools/test_build_unica.py`
ALL OK (612 chaves idênticas nos 5 locales); `tools/test_tecnicas.py`
ALL OK; `cargo test --lib` em `jit/`: 49 passed; harnesses C
(ASan/UBSan) `test_audit_10107`, `test_boundary`,
`test_superlog`, `test_lock_core`, `test_event_fast`,
`test_cheats_mods`: PASS; `test_fetch_driver_pkg.py` 12/12;
`sh -n` nos scripts alterados OK. Java/`android_main.c` não
compilam neste host (sem javac/headers, pré-existente) — prova
de build é o CI quando o Eai mandar "sobe".
