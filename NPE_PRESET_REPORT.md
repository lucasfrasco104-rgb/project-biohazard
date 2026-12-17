# Item 3 — NPE Launcher + preset/VRAM (local, sem push/bump)

Base: `exp/integra-fila-0516` @ `5c7d318`. Sem push/CI/bump/upload.
Sem ResizeBuffers/swapchain/resolução em runtime, sem `re7.exe`,
`samplerLodBias=0.00`/`useEarlyDiscard=False`/GPL off intactos,
suspeitas tela-preta OFF intocadas, nenhuma string nova (paridade
5 idiomas não se aplica).

## 1. NPE `deliverResultsIfNeeded` / `Bundle.getString` — causa

**Provado no código: nenhum código do app chama `Bundle.getString`.**
`grep -rn 'Bundle.getString' android/app/src/main/java/` só encontra
comentários. As únicas leituras de `Bundle` do app são
`b.getBoolean/getInt` (guardadas por `b != null`, Launcher onCreate),
`outState.put*` e os `getExtras()` dos guards. Logo o frame
`Bundle.getString` em objeto nulo é do framework (HyperOS/Xiaomi),
dentro da própria entrega de resultado — a mesma linha exata
(`E ActivityThread: fail in deliverResultsIfNeeded
java.lang.NullPointerException: ... Bundle.getString ... on a null
object reference`) aparece em logs públicos de outros apps em ROM
Xiaomi (ex.: ReVanced Manager, issue "Xiaomi not able to install on
CN rom"), com o resume continuando depois: o framework captura e
loga, o resultado é entregue. Isso bate com o nosso histórico
(retorno do document picker, resultado entregue, log exportado).

**Conclusão honesta: não dá para prometer silenciar essa linha do
logcat a partir do app.** Ela é emitida antes/independente do nosso
callback, sobre um Intent de resultado que quem produz é o picker/
sistema. A única forma de nunca disparar seria abolir
`startActivityForResult` (todos os pickers SAF) — regressão grande
para calar uma linha de log sem efeito funcional. Não feito.

### O que foi garantido do nosso lado (null-safety total)

Novo `Launcher.normalizeIntent(Intent)` — null vira Intent vazio,
Intent sem extras ganha `Bundle` vazio; semântica idêntica
(`getData()`/`hasExtra()`/`get*Extra` iguais), mas super/SDL nunca
recebem null nem extras nulos:

- `Launcher.onCreate`: intent de launch normalizado **antes** do
  `super.onCreate` (MAIN/LAUNCHER normalmente vem sem extras).
  `savedInstanceState == null` fica como está: é o contrato de
  fresh-start do framework, super trata, e fingir um Bundle vazio
  leria como restore. Leituras próprias já eram guardadas.
- `Launcher.onNewIntent` (novo): retorno do jogo usa
  `CLEAR_TOP|SINGLE_TOP` e reusa a instância; sem override,
  `getIntent()` ficava com o intent velho (extras
  `autostart`/`dxvk_ver` obsoletos). Agora normaliza + `setIntent`.
- `Launcher.onSaveInstanceState`: guard de `outState == null`.
- `Launcher.onActivityResult`: mesmo guard de antes, via helper.
- `Re7Activity.onCreate`: normaliza antes do super/SDL
  (`SDLActivity.onCreate` lê `getIntent().getData()`); todas as
  leituras de extras (já guardadas por `in != null && hasExtra`)
  passam pelo intent normalizado. `getArguments()` idem.
- `Re7Activity.onNewIntent` (novo, singleTask): idem.
- `Re7Activity.onActivityResult`: mesmo guard, via helper.
- **Buraco real encontrado no SDL**: picker cancelado entrega
  Intent vazio não-nulo (após nossa normalização) →
  `getData()` null e `getClipData()` null →
  `SDLActivity.onActivityResult` fazia `assert clipData != null`
  (desligado em runtime) e NPE em `clipData.getItemCount()`.
  Corrigido: sem ClipData = cancelamento (lista vazia, igual ao
  caminho `data == null`); item sem Uri é pulado.
- SDL: `metaData` com valor null não NPE mais
  (`bundle.get(key).toString()`); `messageboxCreateAndShow` com
  `args`/arrays nulos ou tamanhos divergentes não NPE/AIOOBE.
- PadView/Quick Menu/HUD: auditado — bateria sticky já tinha
  `if (i == null) return`; nenhuma leitura de Bundle/Intent
  desprotegida. Não há `onRestoreInstanceState` nem
  ActivityResultLauncher no app.

## 2. Preset Mali G99 + VRAM 2048 — causa

O preset de 1 clique **já escrevia** a combinação vencedora
(inclusive `vram_mb=1800`). Os bugs eram de seed/interface:

1. **Label mentiroso**: `hero_profile` default `"mali_g99"` e só ele
   dirigia o rótulo. Instalação nova (res default 1080 no aparelho
   dele, DXVK 1.9.2, HUD off, VRAM default 2048) e qualquer mudança
   manual depois do preset (ex.: VRAM 2048 do `config_snapshot` da
   0.5.22) continuavam mostrando "✓ Mali Helio G99".
2. **Seed VRAM**: default de primeira execução era `2048` em 6
   pontos de leitura, contra o valor validado 1800.
3. `applyMaliG99Preset()` não gravava `hero_profile` (se o perfil
   era Balanced/Custom, o label continuava errado após o preset).
4. Ciclo do botão hero partia do label gravado: divergido, o
   primeiro toque caía em Balanced em vez de aplicar o Mali.

Sobre o 2048 da 0.5.22 especificamente: foi escolha manual do Eai
para testar (registrado na memória do projeto). **Não foi forçado
de volta** — valor salvo/manual continua vencendo sempre; o que
mudou é o default de quem nunca escreveu a pref e o label, que
agora mostra Custom enquanto estiver 2048.

### Correções

- Novo `MaliPreset.java` (puro, testável): única definição dos
  valores do preset Mali e do subconjunto Balanced +
  `matchesMali/matchesBalanced/effectiveProfile/nextProfile`.
  `applyMaliG99Preset` e o Balanced escrevem pelas constantes
  (sem drift silencioso) e o preset grava `hero_profile=mali_g99`.
- Label do hero, linha de config ativa e `config_snapshot`
  (`heroProfile=` efetivo + `heroProfileStored=`) derivam dos
  **valores reais**: Mali só enquanto tudo que o preset escreve
  estiver valendo; Balanced idem (subconjunto que ele escreve);
  resto = Custom. Mudança manual fora do preset sempre vence e
  derruba o label para Custom na hora (`updateSettingButtons` já
  refrescava tudo a cada toque; Quick Menu idem ao voltar).
- Ciclo do hero parte do perfil efetivo: divergido (Custom) →
  1 toque aplica o Mali. Caso Balanced-valores + label Custom
  avança para Mali (senão o ciclo travava re-selecionando Custom).
- Default VRAM de primeira execução: `1800` nos 6 pontos
  (Launcher ×5, Re7Activity ×1) via `MaliPreset.VRAM_MB`.
  Balanced continua escrevendo 2048 explicitamente; ciclo manual
  do botão VRAM inalterado. Nota: `AGENTS.md` ainda diz "VRAM
  default 2048 MB" (0.4.7) — ficou desatualizado com esta mudança;
  não editei house rules neste item, revisar à parte.

### Combinação vencedora — onde cada parte mora

| Item | Mecanismo |
|---|---|
| 960x432 | pref existente `res_mode=540` (surface 960 de largura) + `aspect_mode=full` → altura pela razão do display (432 em 2400x1080). Só prefs; resolução/swapchain em runtime intocados. |
| Interlaced | `interlaced_mode=on` |
| tbdrSafe | `tbdr_safe=true` |
| fps=30 / hud | `fps_cap=30` / `fps_hud=true` |
| vram=1800 | `vram_mb=1800` (preset e novo default) |
| anisotropy=1, samplerLodBias=0.00, useEarlyDiscard=False | **Sem pref**: bloco nativo Mali + DXVK 2.6.9 em `android_main.c` (`sampler_aniso=1`, `lod_bias=0.0`, `use_early_discard=!is_mali_gpu`). O preset seleciona `dxvk_ver=2.6.9`, que é a chave desse bloco; trocar o DXVK manualmente derruba o label para Custom. Overrides de debug `HP_DXVK_SAMPLER_ANISO`/`HP_DXVK_SAMPLER_LOD_BIAS`/`HP_DXVK_USE_EARLY_DISCARD` continuam podendo mudar isso por fora (property de debug, não é pref). |
| GPL off | `dxvk_async=gpl_async` (async on) + força nativa Mali 2.6.9 `gpl_on=0` — intacto. |

## Testes locais

- `tools/TestMaliPreset.java` (novo): **36/36 PASS** — combo exata,
  cada divergência isolada (incl. VRAM 2048) quebra o match, nulls,
  Balanced, effective, ciclo (incl. caso travado), constantes.
- `TestFpsCap` ALL OK, `TestActiveConfigSummary` ALL PASS,
  `TestLogTags` 101 checks OK (regressão).
- Parse-check (JavacTask) dos 5 Java tocados/novos: OK. Sem SDK
  Android local → compilação completa é o CI (não rodado, sem push).
- `python3 tools/audit_clean_tree.py`: AUDIT PASS (221 files).
- `git diff --check`: limpo. Nenhuma string nova.

## Riscos / limites

- A linha HyperOS `fail in deliverResultsIfNeeded` pode continuar
  aparecendo no logcat ao voltar de picker — é do framework, sem
  efeito funcional conhecido; não prometer que sumiu.
- Instalação nova agora mostra "Custom" no hero (antes fingia
  Mali): comportamento honesto, mas é mudança visível; 1 toque no
  perfil (ou no botão do preset) aplica a combinação vencedora.
  Defaults de res/DXVK/HUD de primeira execução **não** foram
  mudados (preset continua opt-in, DXVK default 1.9.2 é regra do
  dono) — só o default VRAM, que era o item pedido.
- Quem já tem `vram_mb` salvo (2048 incluso) não é afetado.
- `onNewIntent` no Re7Activity só atualiza `getIntent()`; extras
  novos não reexecutam o setup de env do `onCreate` (pré-existente,
  launch é sempre processo novo via Launcher).
