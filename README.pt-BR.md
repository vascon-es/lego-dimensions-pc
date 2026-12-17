# LEGO Dimensions PC

[English](README.md) | **Português**

Port nativo **não oficial** do LEGO Dimensions do PS4 (CUSA01176 / CUSA00935, versão 01.24) para Windows x64.

Não é um emulador de PS4. O executável do jogo roda direto no processador do PC, e as bibliotecas do sistema do PS4 foram reescritas para o Windows. Os gráficos do PS4 (GCN) são traduzidos para Vulkan, e os shaders do jogo são traduzidos antes de jogar, a partir dos próprios pacotes do jogo.

> **O projeto não inclui o jogo completo.** O instalador e o zip portátil da versão 4.5.2 incluem o mod completo de localização em espanhol castelhano e italiano. Para jogar, você ainda precisa do **seu próprio dump** do LEGO Dimensions do PS4 e, se quiser, das suas DLCs; o jogo completo, o eboot, os módulos do sistema e os saves não estão incluídos.

## Download

Baixe o instalador (`LEGO_Dimensions_PC_Setup.exe`) ou o zip portátil na página de **[Releases](../../releases)**.

## O que você precisa

- Windows 10 (1803 ou mais novo) ou Windows 11, 64 bits.
- Placa de vídeo com **Vulkan 1.3** e driver atualizado. Testado em AMD Radeon RX 6600.
- **16 GB de RAM**. O jogo usa uns 5 GB; com 8 GB pode funcionar, mas com travadas.
- O dump do jogo: a pasta `CUSA01176` ou `CUSA00935` (com `eboot.bin`, `sce_sys` e `data\chunk*`), **versão 01.24**. Duas estruturas funcionam:
  1. tudo junto: a atualização já dentro do dump (`data\chunk1` com `PATCH.DAT`, `PATCH0.DAT`...);
  2. jogo base + atualização numa pasta separada, `CUSA01176-patch` ou `CUSA00935-patch` (formato do shadPS4), dentro da pasta do jogo ou ao lado dela.
- Opcional: DLCs (uma subpasta por DLC, no formato da pasta `addcont` do shadPS4), controle DS4/Xbox e o app LegoToypad para o portal.
- Jogo, atualização ou DLCs em arquivos `.pkg`: o botão **Extrair PKG...** do launcher extrai no formato acima e preenche as pastas (extração de PKG do shadPS4 0.7.0).

## Como usar

1. Instale (ou extraia o zip) e abra o **LegoDimensionsLauncher.exe**.
2. Escolha a pasta do jogo. A pasta da atualização separada é achada sozinha. Escolha também a das DLCs, se tiver.
3. Clique em **Preparar** (só na primeira vez). Isso converte o `eboot.bin` do seu dump e traduz todos os shaders do jogo para Vulkan. Leva de 20 a 60 minutos.
4. Clique em **JOGAR**.
5. Depois, **Atualizar** no launcher baixa e instala as versões novas das releases do GitHub (a partir da 1.3).

As vozes e os textos em espanhol castelhano e italiano já vêm em `mods\idiomas_ps3_es_it`. Escolha **Español (Castellano)** ou **Italiano** em **Configurações > Jogo > Idioma**; não é necessário baixar, extrair ou instalar os arquivos de idioma à parte. A referência de textos incluída também recompõe colunas de idioma ausentes em um `text.csv` traduzido por fãs. As fontes nativas do Wii U acrescentam falas do PATCH da base, das waves de personagens 1–5, de cinco pacotes de história do Ano 2 (Adventure Time, The A-Team, Ghostbusters, Harry Potter e Mission: Impossible) e dos nomes correspondentes da languagepack Wii U. O dump Wii U não contém uma fonte correspondente para Fantastic Beasts, a história de LEGO Batman Movie ou Goonies; esses pacotes ainda podem ter falas ausentes. Não há substituição por inglês nem espanhol mexicano.

Detalhes e dicas no [LEIA-ME](tools/dist/LEIA-ME.txt).

## Multiplayer online (alfa)

A partir da 4.0 (alfa) dá para jogar com amigos pela internet, como no mod de multiplayer do Marvel's Spider-Man: cada um
joga o seu jogo, e os outros jogadores da mesma área aparecem como personagens que correm, pulam e atacam no seu
mundo. Até 16 jogadores por sala.

1. No launcher, **Configurações > Jogo > Multiplayer online (alfa)**: Ligado (vem Desligado; desligado não muda nada no jogo).
2. **Sala do multiplayer**: um código de sala (**Nova sala** cria um; passe para os amigos), o seu nome e, se
   quiser, uma senha. O servidor já vem preenchido com o público (`wss://lego-dimensions-mp-server.onrender.com`).
3. Quem usar o mesmo servidor e o mesmo código (e a senha) fica na mesma sala.

As salas são privadas: ninguém lista as salas, os códigos do **Nova sala** têm 8 caracteres e a senha é definida por
quem cria a sala. O primeiro a entrar é o dono: no jogo, a tecla **F4** abre a tela da **Sala do multiplayer** para ver quem
está na sala, e o dono pode trancar a sala e expulsar jogadores. O **F3** entra numa sala ou troca de sala sem sair do
jogo (não precisa ligar o multiplayer no launcher para isso). O **F5** abre os Controles de Imagem.

O servidor público é gratuito e dorme depois de 15 minutos sem jogadores. O launcher acorda o servidor assim que
abre (com o multiplayer ligado), então ele costuma estar acordado quando o jogo chega no menu; se não, a primeira
conexão pode levar até um minuto (o jogo tenta de novo sozinho). Dá também para rodar o seu: é um repassador pequeno em
[tools/mp_server](tools/mp_server/README.md) (Node.js, sem dependências), no seu PC ou num serviço grátis do Render.
Os outros jogadores copiam andar, correr, pular e atacar. Todas as figuras funcionam, DLC incluída.

A partir da 4.3 (alfa), **conexão direta (P2P)**: o servidor continua achando os jogadores e levando o que acontece no
mundo, mas o movimento de cada jogador vai direto de PC para PC quando os roteadores deixam (menos atraso, menos carga
no servidor). Quem não tem caminho direto (roteador ou firewall restrito, versão antiga) continua pelo servidor
sozinho. O **F4** mostra **DIRETO** ou **VIA SERVIDOR** ao lado de cada jogador, e a linha **Conexão direta (P2P)**
desliga. Com o P2P ligado, os jogadores da sua sala podem ver o seu IP da internet, como em qualquer jogo P2P. O Windows
pode perguntar uma vez se deixa o jogo usar a rede: permita para o P2P funcionar.

A partir da 4.4 (alfa), o **F4** é um painel de rede no estilo do Radmin VPN: teste da internet (NAT aberta, NAT
simétrica ou UDP bloqueado; o seu IP nunca aparece na tela), cada jogador com uma bolinha de status (**DIRETO**, **VIA
SERVIDOR** ou **SAIU**) e teste de ping (**Enter**), chat da sala (**C** para escrever; as mensagens novas também aparecem
num canto da tela) e as ações de rede: **Criar rede nova**, **Entrar em uma rede (F3)**, **Copiar convite** (código e
senha, para colar no Discord ou no WhatsApp) e **Sair da rede**. O **F3** lembra as últimas 8 redes em que você entrou.

A partir da 4.2 (alfa):
- **Campanha junto:** todo mundo vai para a fase em que o dono da sala está (portal, portas e seleção de fase), então
  dá para jogar a história lado a lado. Cada jogador pode desligar isso no **F4** (**Seguir o dono**).
- **Mundo compartilhado:** objetos que alguém quebra, capangas que alguém derruba, alavancas que alguém puxa, montinhos
  de peças que alguém monta e o avanço da história dentro da fase (portões, quebra-cabeças, coisas que mudam por etapas)
  acontecem no jogo de todos na mesma área. Quem chega depois na área recebe do dono da sala o que já aconteceu ali.
- **Até 16 jogadores visíveis:** o jogo só tem memória para 8 personagens ao mesmo tempo; quando a sala tem mais
  personagens diferentes do que isso, os jogadores a mais aparecem com um personagem já carregado (com o nome deles
  em cima) e viram o personagem certo assim que um espaço libera.

## Estado

- Dá para jogar a história, Vorton e as fases com DLCs, a 60 fps (opção "60 FPS" no launcher).
- Áudio, saves, controle e portal (o Toy Pad de verdade no USB, o app LegoToypad ou um Toy Pad virtual) funcionam.
- Co-op local: até 4 controles; o jogador 2 entra em tela dividida apertando Options.
- Ícones dos botões conforme o controle (Xbox 360, Xbox One/Series, PS3, PS4/PS5, Wii U para controles da Nintendo), montados a partir dos arquivos do próprio jogo; o launcher também deixa fixar um conjunto.
- **LD PC Transfer** (botão no launcher): converte o progresso entre o port, PS4 / shadPS4, Xbox 360 (Xenia), Wii U (Cemu) e PS3 (RPCS3, experimental). O save original não é alterado e o que o destino já tinha vai para a pasta `saves_backup`. Xbox One não dá: os saves dele ficam na nuvem, criptografados.
- **Contador de FPS e info** (opção do launcher, F10 no jogo): FPS, gráfico do tempo de cada quadro, temperatura / uso / clock / consumo / memória da placa de vídeo (AMD pelo ADL, NVIDIA pelo NVML), uso da CPU e RAM no canto de cima, à esquerda.
- **Apelidos dos jogadores** (launcher): os nomes que o jogo mostra no lugar de Player1, Player2...
- **Mods** (botão no launcher): funcionam os mods de PS4 / shadPS4 do LEGO Dimensions - pacotes `.HDR` + `.DAT` (ex. feitos com o BrickVault), pacotes do jogo editados como os `PATCH.HDR` + `PATCH.DAT` dos mods de shadPS4 (entram só os arquivos que mudaram) e arquivos soltos no formato da pasta do jogo. Instale de um `.zip`, `.rar` ou `.7z` e ligue / desligue cada um; os que já estiverem na pasta `CUSA01176-mods` do shadPS4 ou em `CUSA01176\Mods` também entram. Os arquivos do jogo nunca são alterados. Os pacotes de mod com nome próprio entram pelo [Anomaly](https://github.com/connorh315/anomaly), o carregador de mods do LEGO Dimensions de PS4 de connorh315, embutido no port (menu Mods, ligado por padrão). Falas de mod com hashes de evento de som em branco ou sem o sufixo do idioma (ex. o mod de voz do Bart, de connorh315) são consertadas no cache, então tocam com legenda, e o texto do jogo continua valendo com mods grandes.
- **Figuras desligadas**: figuras que o jogo tem mas deixa desligadas (ex. Lord Vortech, figura 73) são liberadas quando uma pasta de mod tem a gravação `.bin` da figura; o personagem é montado no cache com os arquivos do próprio jogo do jogador.
- O app LegoToypad (versão 1.9 Web App Extended inclusa): o launcher tem a opção "Abrir com LegoToypad" para abrir o emulador do portal junto com o jogo, e botão no topo para abrir a qualquer momento.
- **Criar Atalho**: botão no launcher para criar atalhos na Área de Trabalho e no Menu Iniciar.
- Resolução padrão 1080p (1920x1080) e aplicação imediata de configurações (resolução, ícones, idioma) sem precisar clicar em Preparar novamente.
- Tela cheia (opção "Tela cheia" no launcher ou F11 no jogo) e seletor do tamanho da janela ("Resolução"; o jogo continua desenhando em 1920x1080 e é escalado para a janela).
- Opção "Pular todas as cutscenes": qualquer cutscene pode ser pulada, mesmo as que o jogo só deixa pular depois de vistas ou com 100%.
- O controle só mexe no jogo com a janela do jogo na frente: ao clicar no app do Toy Pad, o personagem para.
- Launcher, instalador e telas do port em português ou inglês, conforme o idioma do Windows. O seletor **Idioma** do launcher escolhe na mão (português, inglês, espanhol castelhano, francês, alemão, italiano, holandês, dinamarquês). O instalador e o zip portátil já incluem o mod `mods\idiomas_ps3_es_it`; escolha **Español (Castellano)** ou **Italiano** em **Configurações > Jogo > Idioma**. Não precisa baixar nem instalar os arquivos à parte. A referência de texto incluída pode recompor colunas de idioma ausentes num `text.csv` traduzido por fãs. A cobertura do áudio depende da DLC: há faixas nativas do Ano 2 para Adventure Time, The A-Team, Ghostbusters, Harry Potter e Mission: Impossible; outros pacotes do Ano 2 ainda podem ter falas ausentes por falta de uma fonte equivalente. Não se substitui áudio desses pacotes por inglês nem espanhol mexicano. Para gerar o mod novamente, `tools\setup\idiomas_ps3.py` aceita o DLC15 do PS3 (`--pacote`), a atualização do Wii U (v352; `--wiiu`), o arquivo de DLC do Wii U (`--wiiu-dlc`) e a pasta de DLCs do PS4 (`--addcont`); isso requer `vgmstream-cli` e `ffmpeg` para converter as vozes do PS3.
- Na primeira visita a uma área nova o driver de vídeo ainda compila pipelines. Isso pode dar um engasgo curto, mas os objetos não somem (sem pop-in).
- Cenas muito pesadas (~6000 draws por quadro) ficam abaixo de 60 fps em processadores de 6 núcleos.
- Algumas cenas abertas (por exemplo a tomada aérea de Metropolis) ficam com muito mais névoa que no PS4. Em investigação.
- Só foi testado em placa AMD. Relatos com NVIDIA e Intel são bem-vindos (abra uma *issue* com o log de `build\logs\`).

## Compilar a partir do código

Requer:
- Visual Studio 2022 ou mais novo, com as ferramentas C++ e o **clang-cl**;
- CMake;
- Os cabeçalhos Vulkan estão incluídos. Um [Vulkan SDK](https://vulkan.lunarg.com/) instalado é usado quando disponível; é opcional para compilar o port e continua necessário para o tradutor de shaders abaixo;
- Python 3.

```bat
build.bat                    :: o port -> build\lego_dimensions.exe
tools\dist\build_dist.bat    :: launcher e instalador
```

**Tradutor de shaders** (`tools/shader_compiler_tool`): usa o recompilador de shaders do [shadPS4](https://github.com/shadps4-emu/shadPS4), sem modificações, no commit [`eeecd10`](https://github.com/shadps4-emu/shadPS4/commit/eeecd103f648572b249b422e759e76799274b34c). A única troca é `override/resource_patching_pass.cpp`, que fica nesta pasta.
Instale o Vulkan SDK 1.4 e defina `VULKAN_SDK` para compilar esse tradutor separado.
1. Compile esse commit do shadPS4 (Release, clang-cl).
2. Aponte `SHADPS4_DIR` para ele.
3. Rode `tools\shader_compiler_tool\build.bat`.

**Pacote de distribuição:** `python tools/dist/montar.py` gera o instalador e o zip em `dist\`.

## Licença

GPL-2.0. Veja [LICENSE](LICENSE). As bibliotecas de terceiros e suas licenças estão em [TERCEIROS.md](TERCEIROS.md).

## Aviso

Projeto de fã, sem fins lucrativos. Não tem ligação com o LEGO Group, a TT Games, a Warner Bros. Games ou a Sony Interactive Entertainment. LEGO e LEGO Dimensions são marcas do LEGO Group. PlayStation é marca da Sony. Use só com uma cópia do jogo que você possui.
