# qlaunch-dynbg

Dynamic per-game background plugin (`exLaunch` `AsRtld`) + CardsNX-inspired theme for Nintendo Switch `qlaunch` (`0100000000001000`, HOS `23.0.0-4.176`).

## Fases do Projeto
- **Fase 1 (atual):** Prova de conceito segura — injeta `rtld` + `main.npdm` (com permissão `SdCard`), regista o `TitleID` de cada jogo focado no menu inicial e verifica o painel de fundo `P_Bg_00` (`RdtBg.bflyt`), gravando tudo em `sdmc:/config/qlaunch-dynbg/debug.log` (sem mexer ainda na GPU).
- **Fase 2:** Troca dinâmica de fundo (`sdmc:/config/qlaunch-dynbg/<TitleID>.jpg`) diretamente na textura NVN de `P_Bg_00`, com descodificação em segundo plano e fallback para o wallpaper padrão.
- **Fase 3:** Crossfade suave + tema `.bflyt` personalizado estilo CardsNX (`ResidentMenu.szs` + `common.szs`).

## Instalação (Fase 1)
1. Descarregar `qlaunch-dynbg.zip` nas **Releases** (compilado automaticamente via GitHub Actions).
2. Extrair para a raiz do cartão SD (`atmosphere/contents/0100000000001000/exefs/`).
3. Reiniciar a Switch, mover o cursor entre alguns jogos e verificar `sdmc:/config/qlaunch-dynbg/debug.log`.
4. Para remover em qualquer momento, basta apagar `rtld` e `main.npdm` em `atmosphere/contents/0100000000001000/exefs/`.
