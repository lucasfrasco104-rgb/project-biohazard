# Itens 5+6 — Botão diminuir volume da música + organizar opções desiguais (LOCAL, sem subir)

Branch: `exp/volume-layout-figma` · Base: `def32f2` (0.5.15-exp/code 56, sem bump — bump só na build que ele mandar subir)
Worktree: `~/workspace/re7-volume-layout` · **Nada foi subido/pushado.**

## ⚠️ Bloqueio exato do Figma (não fingido)

Ordem dele: layout criado no Figma primeiro, depois aplicado igual.
O conector Figma está conectado (`/opt/hatch/bin/figma status` → `auth_status: connected`),
a skill `figma-use` foi lida, mas a primeira leitura do design existente falhou:

```
$ /opt/hatch/bin/figma call-tool --name get_metadata --arguments-json '{"fileKey":"ki7r4s7QIDZ1Q9xDwiQRjO"}'
Error: MCP tool failed: You've reached the Figma MCP tool call limit on the Starter plan.
Upgrade your plan for more tool calls:
https://www.figma.com/files/team/1711208347444813414/all-projects?upgrade=mcp_rate_limit_paywall
Use the whoami tool for more plan details.
Learn more: https://developers.figma.com/docs/figma-mcp-server/rate-limits-access/
```

- Design existente (link, sem nó novo criado): https://www.figma.com/design/ki7r4s7QIDZ1Q9xDwiQRjO
- **Nenhum frame/nó novo foi criado no Figma** e nenhuma chamada de escrita foi tentada depois
  do limite (não martelar o provedor). Portanto isto **NÃO é "igual ao Figma"** — é aplicado
  local seguindo as fotos dele (`image_7a492d18-..._3_ho4x.jpg` Settings/Tools e
  `1000485025_4_nofb.jpg` hero/dock) e o estilo já existente no código, para ele aprovar
  por prévia/teste antes de qualquer upload. Quando o limite do Figma liberar (ou plano
  subir), criar o frame com as medidas da tabela abaixo e conferir igual.

## Layout aplicado (medidas para replicar no Figma depois)

Dock inferior do hero — antes pesos desiguais `820 / 330 / 330 / 656`
(Perfil gigante, Cache/Settings apertados, Play médio). Agora:

| Opção | Peso antes | Peso agora | Altura | Estilo |
|---|---|---|---|---|
| Perfil (Mali Helio G99) | 820 | **600** | 52dp | mesmo card glass/stroke |
| Cache (.pdata) | 330 | **300** | 52dp | mesmo |
| **♪ Música (novo)** | — | **300** | 52dp | mesmo card glass/moss dos vizinhos |
| Settings (≡) | 330 | **300** | 52dp | mesmo |
| ▶ LAUNCH GAME | 656 | **536** | 52dp | mesmo gradiente |

- As três opções secundárias (Cache/Música/Settings) ficam **iguais** (300 cada),
  gaps de 8dp iguais, mesma altura, mesma paleta/fundo/música de fundo — características
  do launcher mantidas; só as larguras desiguais foram organizadas.
- Botão de música em duas linhas no mesmo padrão dos vizinhos: `♪ 100%` / `Música`.
- Linhas do Settings já eram iguais (44dp, `addSettingRow`) — não mexidas.

## Comportamento do volume (item 5)

- Cada toque **diminui** um passo: `100 → 75 → 50 → 25 → 0 → 100` (volta ao topo no fim).
- Persiste em `music_volume_pct` (SharedPreferences `re7recomp`), default 100 =
  loudness anterior exata (piano 0.22 + vento 0.08 intactos).
- Aplica **ao vivo** nas duas camadas (`LauncherAmbientAudio.setUserVolumeScale`,
  multiplica `fadeFraction * targetVolume * userVolumeScale`), sem reiniciar a música,
  sem tocar volume do sistema, sem trocar a faixa nem o fundo.
- Valor salvo fora dos passos é tratado como 100 (clamp defensivo).
- `startAmbientAudio()` reaplica o valor salvo antes de tocar (resume/settings/volta do jogo).

## Arquivos

- `Launcher.java` — pref, botão no dock, ciclo, pesos organizados.
- `LauncherAmbientAudio.java` — `userVolumeScale` + `setUserVolumeScale()`.
- `strings.xml` ×5 — `hero_music`, `hero_music_volume_desc` (%1$d%%) em
  en / de / pt-BR / zh-CN / es.

## Testes (locais, sem build/CI — build só com "sobe" dele)

- Strings 5 locales: XML válido nos 5, **267 chaves em cada, 0 missing/0 extra**,
  format specifiers idênticos (`%1$d`, `%%`) nas chaves novas.
- `python3 tools/audit_clean_tree.py` → **AUDIT PASS (189 files clean)**.
- Diff conferido: nenhum toque em ResizeBuffers/resolução/swapchain/re7.exe,
  nenhuma chave de config inventada, versão não bumpada (nada subiu).
- Não provado: compilação Android/CI e visual no celular — só a build + teste dele
  provam. Risco visual a conferir na prévia: texto do perfil no card mais estreito
  (600 vs 820) e o dock com 5 cards em telas menores.

## Pendente para o revisor / para ele

1. Revisor (regra dos 2 agentes) conferir o diff antes de qualquer upload.
2. Figma: quando liberar, criar frame com a tabela acima no design existente e
   mandar prévia para ele aprovar "igual" — até lá, não chamar de igual ao Figma.
3. Upload só com "sobe" explícito dele, com bump de versão novo (nunca reusar 56).
