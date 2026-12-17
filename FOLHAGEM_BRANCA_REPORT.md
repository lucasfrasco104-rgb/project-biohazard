# RE7 — folhagem branca estourada (ajuste local pós-0.5.18, sem push/bump)

Data: 2026-12-17. Clone: `~/workspace/re7-integra2`, branch
`exp/integra-fila-0516`, base `a09a0f9` (0.5.18-exp/code 59).
Pedido do Eai: localizar o perfil Mali do `dxvk.conf` e ajustar
`useEarlyDiscard=False`, `floatControls=True`, verificar
`disableMsaa`/sanitização NaN. Regras do agente pai aplicadas onde
conflitam (um default por vez; guard provado não se quebra; sem
push/upload/bump). **Nada foi pushado; versão continua
0.5.18-exp/code 59.**

## Onde o perfil é gerado

Tudo em `android/native/android_main.c`, dentro de `SDL_main`, na
escrita do `<userdir>/dxvk.conf` (só quando `DXVK_CONFIG_FILE` não
está setado; `env_from_property()` roda antes, linha ~1173, então
`debug.re7recomp.env` alcança os parses abaixo):

- Detecção Mali: linhas ~1310-1312 (`is_mali_gpu`: vendor `0x13B5`
  via `RE2_VK_VENDOR_ID` ou nome da GPU contendo "Mali";
  `mali_269_no_gpl = is_dxvk_269 && is_mali_gpu`). Nos logs 0.5.17 o
  bloco Mali 2.6.9 foi emitido, logo a detecção funciona no celular
  do Eai (PanVK).
- Parse `HP_DXVK_USE_EARLY_DISCARD`: linhas ~1339-1340.
- Parse novo `HP_DXVK_FLOAT_CONTROLS`: linhas ~1341-1343.
- Bloco comum (todos os backends/GPUs), linhas ~1403-1413:
  `d3d11.disableMsaa = True`, `d3d11.maxFeatureLevel = 11_0`,
  `d3d11.maxTessFactor = 8`, `d3d11.relaxedBarriers`,
  `d3d11.floatControls` (agora `%s`), `dxgi.maxFrameLatency`.
- Bloco Mali 2.6.9 (`mali_269_no_gpl`), linhas ~1492-1522:
  `dxvk.useEarlyDiscard = %s`, `zeroWorkgroupMemory=False`,
  `forceSampleRateShading=False`, `samplerAnisotropy=2`,
  `samplerLodBias`.
- Bloco 1.10.3, linhas ~1562-1571: `dxvk.useEarlyDiscard = %s`,
  `shrinkBindingSlots=True`, `maxQueuedFrames=1`,
  `allowMapFlagNoWait=True`.
- Log de prova no fim da escrita do conf (~linha 1577):
  `[dxvk] conf: ... floatControls=%s useEarlyDiscard=%s` (novo).

## Evidência do guard floatControls (verificado antes de mudar)

- `gfx/dxvk/prepare.py:84-95` e `gfx/dxvk/prepare_1103.py:480-489`:
  o guard é **só do driver proprietário Qualcomm** (visto no Adreno
  830, driver 512.800.72): fragment shader com execution mode
  `SignedZeroInfNanPreserve` (`VK_KHR_shader_float_controls`) lê
  `gl_FragCoord` como (0,0); como todo passe fullscreen do engine
  deriva UV de `SV_Position`, a cadeia de pós-processamento inteira
  colapsava pra um texel. O patch faz o default do DXVK ser `False`
  **somente** quando
  `driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY_KHR`; em qualquer
  outro driver o default do próprio DXVK é `True`, e uma entrada no
  `dxvk.conf` sobrescreve.
- PanVK é Mesa, não Qualcomm proprietário: essa classe de bug não
  se aplica ao Mali-G57 do Eai. O `floatControls = False`
  incondicional no bloco comum veio do fork base orientado a Adreno
  (`git log -S` aponta o commit base `7d97b4e`, project-nemesis) e
  nunca foi validado como necessário no Mali — ele só sobrescrevia
  o default `True` do DXVK.
- `gfx/dxvk/prepare_269.py` **não tem patch de floatControls**: no
  backend de jogo 2.6.9, o valor do `dxvk.conf` é o único controle.
- Sem float controls, o driver fica livre pra flush/fast-math de
  NaN/Inf em iluminação/bloom — mecanismo plausível (**hipótese não
  provada**) pra céu/folhagem estourados de branco. Nenhum erro de
  textura/shader nos logs 0.5.17, então nenhum culpado é provado.
- Sanitização NaN própria: **não existe** no projeto (grep em
  `gfx/` + `android/native/` por NaN/InfNan/SignedZero/denorm só
  acha o guard acima e coisas não relacionadas). O único controle
  NaN/Inf é o próprio `floatControls`.

## O que mudou e por quê (um default por vez)

`android/native/android_main.c` (único arquivo de código):

1. **`d3d11.floatControls`: Mali passa a emitir `True` por padrão**
   (o default pretendido do DXVK, fora do guard Qualcomm).
   Não-Mali continua emitindo `False` exatamente como hoje, e env
   **não** consegue sobrescrever o guard Adreno provado.
   Kill-switch: `HP_DXVK_FLOAT_CONTROLS=0` (via
   `debug.re7recomp.env`) volta pra `False` no Mali sem rebuild, se
   a cadeia de pós quebrar. Risco residual honesto: `True` nunca
   rodou no PanVK deste jogo; se o PanVK tiver bug parecido com o
   do Qualcomm, o sintoma esperado é pós-processamento quebrado
   visível na hora (não há evidência de crash/tela preta), e o
   kill-switch reverte.
2. **Log `[dxvk] conf:` agora inclui `floatControls=` e
   `useEarlyDiscard=`** — prova no log de qual valor foi emitido,
   sem depender de screenshot.

## O que NÃO mudou e por quê

- **`dxvk.useEarlyDiscard` continua `True` por padrão** (pedido era
  `False`): é proteção validada (evidência WinlatorMali adotada em
  0.4.4 `ab08238`, fixada no bloco Mali 2.6.9 em 0.5.11 `4dd86fd`) e
  virar os dois defaults juntos destruiria o bisect — se a folhagem
  normalizar, não daria pra saber qual dos dois foi. O A/B já
  existe: `HP_DXVK_USE_EARLY_DISCARD=0` emite `False` nos blocos
  Mali 2.6.9 e 1.10.3. Se o teste do floatControls não resolver, o
  próximo passo é esse A/B, e só então discutir default.
- **`d3d11.disableMsaa = True`: só verificado, não mudado.** Bloco
  comum desde o fork base/0.4.8; religar MSAA no TBDR do Mali-G57
  custa banda/fill e não há prova ligando MSAA desligado ao branco
  estourado (o preset low/interlaced nem pede MSAA). Sem prova, não
  muda.
- **`d3d11.maxFeatureLevel = 11_0`: só verificado, não mudado.**
  Comentário nas linhas ~1385-1390: limita o nível D3D11 reportado
  ao que o RE7 (DX11 non-RT) precisa, evitando caminhos 11_1/12_x
  que o PanVK pode expor mal. Nenhuma relação provada com a
  folhagem; subir o nível é risco de compatibilidade sem ganho.
- Intocados, conforme regras: ResizeBuffers/CreateSwapChain/
  resolução/SurfaceView/buffer count, `re7.exe`, VRAM 1800,
  `gplAsyncCache=False` (GPL não religado), `minSwapchainLatency=
  False` no Mali, ADPF, MP4, `mali_crash_log.txt`, as 4 suspeitas
  da tela preta (JIT-deep, cache v6/v7, NEON copy, IO/dircache)
  continuam desligadas por padrão, cache v5 não apagado, versão
  sem bump.

## Testes locais

- Harness host do parse (espelha as expressões do código,
  `-Wall -Wextra -Werror`): Mali default→True, `=0`→False,
  vazio/`1`/`2`→True; não-Mali sempre False (env não sobrescreve);
  useEarlyDiscard default→True, `=0`→False — **OK**.
  (Com `-fsanitize=address` o LeakSanitizer falhou por ambiente/
  ptrace antes de rodar; rerodado sem ASan.)
- `cargo test` em `jit/`: **40 passed, 0 failed**.
- `python3 tools/audit_clean_tree.py`: **AUDIT PASS (208 files
  clean)**. `git diff --check`: limpo.
- **Sem SDK Android local**: nenhum compile Android afirmado; C
  conferido por leitura/diff. Prova de build é CI, após revisão
  independente e ordem de subida do Eai.

## Um teste essencial no celular (quando subir, com bump próprio)

Instalar a build nova, confirmar a versão, abrir a mesma cena da
floresta do screenshot 0.5.17 e comparar foto + log:

- Log deve mostrar `[dxvk] conf: ... floatControls=True
  useEarlyDiscard=True`.
- Se céu/folhagem normalizarem → hipótese floatControls confirmada
  na prática; manter default Mali `True`.
- Se continuar branco → próximo A/B, mesma cena, com
  `debug.re7recomp.env` `HP_DXVK_USE_EARLY_DISCARD=0` (um por vez).
- Se o pós-processamento quebrar (imagem colapsada/estranha) →
  `HP_DXVK_FLOAT_CONTROLS=0` reverte sem rebuild; reportar foto/log
  e o default volta a ser discutido.

## Riscos

- `floatControls=True` inédito no PanVK+RE7: risco visual (pós
  quebrado), reversível por env; sem evidência de crash.
- A causa do branco continua **hipótese**: pode ser outro fator
  (preset low/interlaced, samplerLodBias, relaxedBarriers etc.) —
  por isso um default por vez e log de prova.
- Detecção `is_mali_gpu` falsa-negativa emitiria `False` (comporta-
  mento atual, sem regressão); nos logs 0.5.17 ela funcionou.
