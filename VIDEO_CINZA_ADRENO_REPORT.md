# Vídeo cinza no Snapdragon 8 Elite (Adreno 830) — relatório

Data: 2026-12-19. Base: `a8ed180` (1.0.15/code 87), branch local
`exp/fix-video-cinza-adreno`, worktree `~/workspace/re7-video-cinza`.
Local apenas: sem push, sem bump de versão, sem commit público.

## Relato

Amigo com Snapdragon 8 Elite (Adreno 830), Biohazard 7 1.0.15: na
primeira entrada no jogo, a tela de vídeo mostra só cinza, sem vídeo.
Sem log, sem driver/DXVK/config confirmados. **Tudo abaixo é hipótese
rotulada, não fato provado nesse aparelho.**

## Hipótese principal (forte, mas não provada nesse aparelho)

O driver Qualcomm proprietário (o Auto em Adreno 8xx) tem um bug já
documentado neste repo: fragment shader que declara o execution mode
`SignedZeroInfNanPreserve` lê `gl_FragCoord` como (0,0); passes
fullscreen derivam UV de `SV_Position`, então a cadeia colapsa pra um
único texel = cor uniforme. Cinza uniforme na tela de vídeo é
consistente com isso.

A lacuna: o guard provado existe nas versões antigas, mas **não** no
DXVK 3.2.1 (o padrão) nem em 3.2.0/3.1.1/3.1.0 — nessas versões não há
chave `d3d11.floatControls` e os flags de preserve eram setados
incondicionalmente a partir das propriedades Vulkan 1.2.

### Evidências (arquivo:linha, base a8ed180)

- Auto em Adreno 8xx fica no System Qualcomm proprietário:
  `android/native/vk_driver.cpp:514` (`isTurnipAutoGpu` só roteia 6xx
  sempre e 7xx com Vulkan < 1.3 pra Turnip v26; comentário em
  `vk_driver.cpp:525-528`: "Adreno 7xx >= 1.3 and 8xx (e.g. Odin 3
  Adreno 830) stay on System Vulkan"). Turnip Gen8 V39 é explícito
  apenas (`vk_driver.cpp:706-722`).
- Bug documentado no repo: `gfx/dxvk/prepare.py:85-94` (1.9.2, Adreno
  830 driver 512.800.72): `floatControls` default off só quando
  `driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR`. Mesmo guard em
  `gfx/dxvk/prepare_1103.py:480-489` e `gfx/dxvk/prepare_pan.py:479-488`.
- DXVK 2.7.1/2.7.0/2.6.2 cobertos via conf: `float_controls` é
  `is_mali_gpu && ...` (`android/native/android_main.c:1835`), emitido
  como `d3d11.floatControls = False` fora do Mali
  (`android_main.c:1990-1991`); a chave **não** é emitida pra
  3.2.1/3.1.1/3.2.0/3.1.0 porque não existe upstream
  (`android_main.c:1984-1991`, comentário explícito).
- Upstream 3.1.1 local (`~/workspace/dxvk311-src`, só leitura):
  `src/dxvk/dxvk_device.cpp:834-839` seta
  `SupportsSzInfNanPreserve16/32/64` direto de
  `m_properties.vk12.shaderSignedZeroInfNanPreserveFloat*`, sem exceção
  de driver. `m_adapter->matchesDriver(...)` existe e já é usado no
  mesmo arquivo (ex.: linha 726, inclusive com
  `VK_DRIVER_ID_QUALCOMM_PROPRIETARY`); assinatura em
  `src/dxvk/dxvk_adapter.h:279` (`VkDriverIdKHR`), implementação em
  `dxvk_adapter.cpp:368-372` (compara com `properties.vk12.driverID`).
- Fechar os 3 flags fecha também o float-controls-2:
  `dxvk_shader_ir.cpp:2125-2126` só habilita `options.floatControls2`
  se o flag SzInfNanPreserve32 estiver setado; e
  `supportsZeroInfNanPreserveF16/F32/F64` vêm dos mesmos flags
  (`dxvk_shader_ir.cpp:2129-2131`).

## Correção implementada (local, working tree)

Step 15 novo, idêntico nos 4 prepare scripts da família 3.x, inserido
antes do "Final sweep", seguindo o padrão `replace()` existente
(âncora exata; se upstream mover/renomear o bloco, o build falha alto
em vez de perder o guard em silêncio):

- `gfx/dxvk/prepare_321.py:797-845` (guard em `:836`)
- `gfx/dxvk/prepare_320.py` (guard em `:843`)
- `gfx/dxvk/prepare_311.py` (guard em `:844`)
- `gfx/dxvk/prepare_310.py` (guard em `:846`)

O patch em `src/dxvk/dxvk_device.cpp` envolve os três
`SupportsSzInfNanPreserve16/32/64` em
`if (!m_adapter->matchesDriver(VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR))`.
Só isso. Nenhum outro driver muda (Mali/PanVK, Turnip — driverID Mesa —
e demais seguem idênticos), nada removido, padrão DXVK 3.2.1+FristOneRR
e fallback 2.6.9+rc17 intactos.

Cache: no fonte 3.1.1, as opções de compilação inteiras (incl. flags
SPIR-V) entram no hash/igualdade da chave do cache de shaders
(`dxvk_shader_ir.cpp:11-15` e `:26-30`; lookup em
`dxvk_shader_cache.cpp:32-38`). Logo, no Qualcomm os shaders afetados
recompilam sozinhos após atualizar — sem limpar cache — e no Mali os
flags não mudam, cache preservado. (Verificado no fonte 3.1.1 local;
assume-se o mesmo desenho nas outras 3.x, a confirmar no CI/revisão.)

## Testes rodados (locais)

- `python3 -m py_compile` nos 4 scripts: OK.
- Extração via AST do `replace()` do step 15 dos 4 scripts: âncora
  antiga idêntica nos 4; bloco novo idêntico exceto o nome do script
  no comentário.
- Âncora aplicada contra **cópia temporária** de
  `~/workspace/dxvk311-src/src/dxvk/dxvk_device.cpp`: exatamente 1
  ocorrência, patch aplica, guard presente 1x, delta de chaves +1/+1;
  arquivo original inalterado (sha256 conferido antes/depois).
- Fail-loud: âncora mutada → contagem 0 → `replace()` dá `sys.exit`
  (semântica existente dos scripts).
- Enum compilado contra o header Vulkan do próprio fonte 3.1.1:
  `VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR == VK_DRIVER_ID_QUALCOMM_PROPRIETARY == 8`
  (alias em `vulkan_core.h:6342`), compatível com `VkDriverIdKHR`.
- Não rodado: `prepare_311.py` completo (sem `glslangValidator` nesta
  máquina; ele compila shaders no step 2) e nenhum build de APK.
  Âncora nos fontes 3.2.1/3.2.0/3.1.0 não verificada localmente (sem
  fonte local dessas versões) — se diferir, o prepare falha alto no CI,
  que é o comportamento desejado, mas precisa da revisão/CI antes de
  qualquer "sobe".

## Risco

- Baixo e localizado: só o driver Qualcomm proprietário perde o
  SignedZeroInfNanPreserve — exatamente o comportamento já provado do
  guard antigo (`floatControls=False` nesse driver). O custo conhecido
  é o driver poder fazer fast-math de NaN/Inf/signed-zero nesse
  caminho; é o trade já aceito pra esse driver nas versões antigas.
- Não toca ResizeBuffers/resolução/swapchain/re7.exe; 5 flags de tela
  preta seguem OFF; cache `re2jit-v8`, `samplerLodBias=0.00`,
  `useEarlyDiscard=False` intactos; DXVK 2.4.1 não entra.
- Risco principal é a hipótese estar errada (sem log do aparelho): aí o
  guard é inofensivo mas o cinza continua — ver hipótese secundária e
  o teste A/B abaixo, que confirma/refuta **sem build nova**.

## Como testar

### Hoje, sem build nova (amigo, um teste de cada vez)

1. **Mais limpo (mesmo driver, só float controls muda):** manter
   driver em Auto/System e trocar só o DXVK pra **2.7.1** (que recebe
   `floatControls=False` fora do Mali). Reiniciar o app e entrar no
   jogo. Se o vídeo aparecer → confirma forte a hipótese e esta
   correção. Se continuar cinza → hipótese enfraquece.
2. **Alternativa (mesmo DXVK, troca o driver):** voltar DXVK pra
   3.2.1 e selecionar explicitamente **Turnip Gen8 V39**. Se o vídeo
   aparecer → o caminho System Qualcomm está implicado (consistente
   com a hipótese; Turnip não tem esse bug de `gl_FragCoord`).
3. Em qualquer resultado, mandar o **zip de diagnóstico** — o log
   mostra driver/DXVK efetivos e a linha `[mf-codec] output format`
   (ver hipótese secundária).

### Depois de uma build com esta correção (só com "sobe" + bump)

Mesma config de hoje (Auto + DXVK 3.2.1), só atualizar o APK por cima
e entrar no jogo: o vídeo deve aparecer, sem limpar cache. Se seguir
cinza, mandar o diagnóstico — próximo suspeito é o repack NV12.

## Hipótese secundária (só avaliação, nada implementado)

Repack NV12/AMediaCodec em `runtime/src/re2_compat.c`:

- O decoder é configurado pedindo NV12 (color format 21) em
  `re2_compat.c:793-798`; se falhar, cai pro formato default do
  aparelho ou pro decoder software `c2.android.avc.decoder`
  (`:799-817`) — e formato default em Qualcomm pode ser vendor.
- O formato de saída real é lido e logado (`mf_vid_update_format`,
  `:712-737`; log `color=%#x stride/slice/crop` em `:735-736`), mas o
  repack (`mf_vid_repack_nv12`, `:851-920`) só distingue planar I420
  (19, `:884`) de "semi-planar" — qualquer outro `color_fmt`, inclusive
  vendor QOMX citados no comentário `:903`, é tratado como NV12 linear
  com `stride`/`slice_h` (`:902-914`).
- Se a saída for tiled/UBWC (comprimida), a cópia linear geraria
  imagem embaralhada/listrada, não cinza uniforme — sintoma menos
  consistente com o relato. Linhas fora do buffer são puladas em
  silêncio (`:877-879`, `:910-912`) e o fundo preto só é pintado se o
  crop for menor que o alvo (`:869-873`); stride/slice errados
  poderiam deixar regiões sem escrita, mas isso também não explica
  bem um cinza limpo e uniforme.
- Veredito: hipótese secundária real, porém mais fraca. O log decide:
  `color=0x15` (21) com stride/slice sãos → repack provavelmente ok,
  volta pra hipótese principal; `color=0x7f...` (vendor) → ela sobe e
  aí sim vale discutir forçar decoder software ou tratar o formato.
  Nada implementado agora, de propósito.

## Auto 8xx deveria ir pra Turnip Gen8? Não (recomendação)

Não mudar o default agora: Gen8 V39 é driver não testado nesse
aparelho nem na base 8xx em geral; virar Auto pra todo Adreno 8xx
troca um caminho conhecido (System, que o guard corrige na raiz) por
risco de crash/perf/regressão sem teste, e ainda mascara a causa. O
Gen8 continua como opção explícita — perfeito pro A/B acima. Revisitar
só se o guard falhar **e** o Gen8 se provar no aparelho do amigo.

## Estado

- Worktree: `~/workspace/re7-video-cinza`, branch
  `exp/fix-video-cinza-adreno` sobre `a8ed180`, só working tree
  (4 prepare scripts + este relatório), sem commit/push/bump.
- Worktree principal (`re7-integra2`, visual) e `re7-auto-update`
  não foram tocadas.
- Próximo passo é do revisor (regra dois agentes) e da decisão do Eai;
  upload só com "sobe" explícito e bump de versão.
