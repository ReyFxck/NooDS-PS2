# TESTE POC, NÃO DEE ESPECTATIVAS AINDA :((((

# BASE COMMIT: `392d9631c4b2a748b8dd460caa1643f79ffaca7f` -- DATA: 29/09/2021

> Este repositório é um experimento/POC de port do NooDS para PlayStation 2. Não existe promessa de compatibilidade, desempenho ou lançamento.

# NooDS-PS2 — objetivos

[Lista mestre de 100 tarefas e prioridades atuais](docs/PS2-ROADMAP.md).

## Regras do projeto

- [x] Usar o NooDS oficial como base.
- [x] Congelar a base no commit `392d9631c4b2a748b8dd460caa1643f79ffaca7f` de 29/09/2021.
- [ ] Manter o core do NDS separado do backend específico de PS2.
- [ ] Não adicionar hacks específicos por jogo.
- [ ] Não atualizar o upstream inteiro automaticamente; trazer correções novas somente quando forem realmente úteis ao port.
- [ ] Preservar os avisos de copyright/licença e cumprir a GPLv3.
- [ ] Priorizar desempenho no hardware real do PS2 sem quebrar comportamento essencial do NDS.

## Bring-up / PS2SDK

- [x] Criar `Makefile.ps2` usando PS2SDK.
- [x] Criar a camada de plataforma PS2 sem poluir o core.
- [x] Remover do build PS2 dependências de desktop que não sejam necessárias.
- [ ] Gerar um `.elf` mínimo executável no PCSX2 e no hardware real.
- [ ] Inicializar serviços básicos do PS2 necessários ao port.
- [x] Adicionar logging serial/console útil para depuração.
- [x] Garantir que falhas de inicialização produzam mensagens claras em vez de simplesmente travar.
- [x] Criar build Debug e Release separados.

## Arquivos, BIOS, firmware e ROMs

- [x] Implementar suporte inicial a `host:` / hostfs para desenvolvimento rápido no PCSX2.
- [x] Permitir abrir e validar ROMs `.nds` diretamente por `host:` no bootstrap de testes.
- [x] Configurar o core PS2 para carregar BIOS/firmware por `host:`.
- [ ] Permitir carregar/salvar saves por `host:` durante desenvolvimento.
- [ ] Adicionar suporte a `mass:` para USB.
- [ ] Adicionar suporte a Memory Card quando fizer sentido.
- [ ] Avaliar HDD/APA e outros dispositivos posteriormente sem acoplar o core a um filesystem específico.
- [x] Forçar no PS2 o modo file-backed/por seções do NooDS para não exigir a ROM inteira na RAM.
- [x] Tratar ROMs maiores que a memória disponível sem cópia integral no backend PS2.
- [ ] Validar erros de arquivo ausente, BIOS inválida, firmware inválido e ROM inválida. O backend já detecta BIOS9 sintético zerado e bloqueia M3+.

## Core NDS

- [x] Fazer o core inicializar no EE sem frontend desktop (M2 confirmado no NetherSX2 em 23/10/2026).
- [x] Fazer ARM9 iniciar e executar instruções (primeiro `runFrame()` retornou no NetherSX2 em 23/10/2026).
- [x] Fazer ARM7 iniciar e executar instruções (primeiro `runFrame()` retornou no NetherSX2 em 23/10/2026).
- [ ] Validar mapa de memória. RCNT `0x04000134` do ARM7 agora possui latch R/W mínimo; `0x04000204` (EXMEMCNT/EXMEMSTAT) agora possui o stub `0x6000` usado pelo NooDS atual; VRAM ainda precisa de correção.
- [ ] Validar IRQ/exceptions. O teste de 30 frames mostrou que jogo comercial não deve ser executado com BIOS9 sintético: IRQ/SWI do ARM9 usam os vetores do BIOS9.
- [ ] Validar timers.
- [ ] Validar DMA.
- [ ] Validar IPC ARM9 ↔ ARM7.
- [ ] Validar acesso ao cartucho.
- [ ] Validar saves. RDSR `0x05` de EEPROM/FRAM agora retorna status pronto (`0x00`); ainda faltam WREN/WRDI/WRSR e persistência completa.
- [ ] Validar sincronização do scheduler.
- [ ] Criar testes determinísticos para CPU, memória, DMA, timers e IPC.
- [ ] Criar mecanismo de comparação de estado para detectar regressões.

## Vídeo / GS

- [x] Executar o caminho de apresentação de um framebuffer no GS (M5 chegou até upload das duas telas e apresentação no NetherSX2 em 30/10/2026; aparência visual ainda precisa de screenshot).
- [ ] Exibir as duas telas do NDS.
- [ ] Implementar layout vertical.
- [ ] Implementar layout lado a lado.
- [ ] Implementar tela principal grande + secundária pequena.
- [ ] Implementar troca rápida de layout.
- [ ] Medir custo do renderer 2D por software original.
- [ ] Identificar operações 2D que podem ser transferidas ao GS.
- [ ] Implementar caminho acelerado no GS sem hacks por jogo.
- [ ] Medir custo do renderer 3D por software original.
- [ ] Mapear operações 3D compatíveis diretamente com o GS.
- [ ] Avaliar uso de VU0/VU1 para geometria/conversões que realmente tragam ganho.
- [ ] Manter fallback correto para efeitos que o GS não reproduza diretamente.
- [ ] Adicionar frameskip configurável.
- [ ] Evitar conversões e cópias de framebuffer desnecessárias.

## Controles / touchscreen

- [x] Mapear D-pad e botões do DualShock 2 para os controles do NDS (○=A, ×=B, △=X, □=Y, Start/Select, L1/R1).
- [x] Usar analógico direito como posição de touchscreen (mapeamento absoluto). O backend de pad é não-fatal: se PADMAN/controle não abrir, a emulação continua sem input.
- [x] Adicionar botão para toque: R2 mantém a stylus pressionada; configuração/remapeamento fica para depois.
- [x] Adicionar modo de manter stylus pressionado enquanto R2 estiver segurado.
- [ ] Permitir trocar as telas por botão.
- [ ] Avaliar suporte a mouse USB posteriormente.
- [ ] Emular ação simples de “soprar no microfone” por botão para jogos que só exigem ruído.

## Áudio / SPU2

- [ ] Fazer o mixer do NDS produzir PCM corretamente.
- [ ] Criar saída de áudio pelo SPU2.
- [ ] Implementar buffering estável.
- [ ] Sincronizar áudio sem usar hacks específicos por jogo.
- [ ] Medir o custo real do mixer.
- [ ] Avaliar otimizações específicas do PS2 somente depois da saída básica funcionar.

## Memória

- [ ] Criar orçamento explícito dos 32 MB de RAM do PS2.
- [ ] Reduzir/substituir os quatro mapas planos de 1.048.576 ponteiros do core (read/write ARM9/ARM7), que são um alvo crítico de RAM no PS2.
- [ ] Medir memória usada pelo core. `sizeof(Core)` atual no R5900: 24.317.632 bytes (~23,19 MiB); ainda falta medir alocações dinâmicas.
- [ ] Medir memória usada por framebuffers/renderers.
- [ ] Criar cache de ROM com tamanho configurável.
- [ ] Evitar alocações por frame.
- [ ] Remover buffers duplicados sempre que possível.
- [ ] Detectar e registrar falta de memória de forma controlada.

## Desempenho / CPU

- [ ] Criar contador de FPS e frametime.
- [ ] Criar métricas separadas de ARM9, ARM7, GPU2D, GPU3D, áudio e scheduler.
- [ ] Medir o interpreter original antes de otimizar.
- [ ] Identificar os gargalos reais no R5900.
- [ ] Otimizar caminhos quentes de memória.
- [ ] Reduzir dispatch/overhead do interpreter onde possível.
- [ ] Planejar um JIT ARM/Thumb → R5900.
- [ ] Implementar cache de blocos do JIT.
- [ ] Implementar invalidação correta de código recompilado.
- [ ] Implementar ARM9 → R5900.
- [ ] Implementar ARM7 → R5900.
- [ ] Validar JIT contra o interpreter usando testes determinísticos.
- [ ] Só ativar JIT por padrão depois de estabilidade suficiente.
- [ ] Avaliar uso do IOP apenas onde existir ganho real; não mover ARM7 para o IOP só por terem clocks parecidos.

## Compatibilidade e testes

- [ ] Criar ROM/homebrew de teste mínima para boot.
- [ ] Criar conjunto de testes de ARM e Thumb.
- [ ] Criar testes de DMA.
- [ ] Criar testes de timers.
- [ ] Criar testes de IPC.
- [ ] Criar testes de GPU2D.
- [ ] Criar testes de GPU3D.
- [ ] Criar testes de áudio.
- [ ] Testar primeiro no PCSX2 usando `host:`.
- [ ] Repetir marcos importantes em PS2 real.
- [ ] Registrar FPS, RAM e falhas de cada teste.
- [ ] Não considerar “abre o jogo” como compatibilidade; validar progressão e estabilidade.
- [ ] Corrigir causas no core, nunca adicionar `if (game == X)`.

## Marcos

- [x] M0 — PS2 ELF inicia e escreve log (confirmado no NetherSX2 em 23/10/2026).
- [ ] M1 — arquivos podem ser lidos por `host:`.
- [x] M2 — BIOS/firmware/ROM são carregados pelo backend PS2 e o `Core` é construído (confirmado no NetherSX2 em 23/10/2026).
- [x] M3 — ARM9 e ARM7 executam sem crash imediato; primeiro `runFrame()` retornou com 560.190 ciclos no NetherSX2 em 23/10/2026.
- [x] M4 — primeiro framebuffer completo é produzido e recuperado; hash `E7911DC5` confirmado no NetherSX2 em 30/10/2026.
- [x] M5 — duas telas aparecem continuamente no GS; NSMB já atravessa boot, menus e cutscene longa no NetherSX2 com BIOS/firmware reais.
- [ ] M6 — controles e touchscreen funcionam.
- [ ] M7 — áudio funciona pelo SPU2.
- [ ] M8 — homebrew simples executa de forma estável.
- [ ] M9 — primeiro jogo comercial chega ingame sem hack específico.
- [x] M10 — profiling identificou como gargalos principais o loop compute ARM9, GPU2D `extended-tiled` e I/O de ROM no NetherSX2.
- [ ] M11 — JIT R5900 executa blocos ARM/Thumb e passa testes contra interpreter.
- [ ] M12 — primeiro título comercial atinge velocidade jogável.
- [ ] M13 — backend GS reduz de forma mensurável o custo de GPU.
- [ ] M14 — build funciona no PCSX2 e em PS2 real com resultados reproduzíveis.

## Critério para deixar de ser apenas um POC

Este projeto continua sendo considerado POC até que exista, no mínimo:

- [ ] boot reproduzível em PS2 real;
- [ ] carregamento de ROM sem depender de hacks por título;
- [ ] vídeo das duas telas;
- [ ] input/touch funcional;
- [ ] áudio funcional;
- [ ] pelo menos um conjunto de testes determinísticos passando;
- [ ] pelo menos um jogo comercial executando de forma estável e jogável;
- [ ] documentação suficiente para outra pessoa reproduzir o build e os testes.


## Estado atual do bootstrap PS2

**Resultado com dumps reais:** NSMB saiu do framebuffer totalmente branco no frame 19 com hash `9598DDC5`; 49.152 pixels permaneceram brancos (exatamente uma tela DS). O M5 apresentou esse frame sem erro. O stream agora continua sem limite artificial, com estatísticas separadas para a tela superior e inferior a cada 60 frames.\n\n**Estado de compilação:** o CI PS2 compila e linka ELFs Release, Profile e Debug para R5900. Os quatro page maps planos que consumiam ~16 MiB em ponteiros no PS2 foram substituídos por tabelas esparsas; o build imprime `sizeof(Core)` e bytes reais das page tables em runtime. No Android, o acesso a ROM/BIOS reais pelo `host:` depende de habilitar Host Filesystem e da configuração do loader. M3 foi confirmado: o primeiro `runFrame()` retornou com 560.190 ciclos. M5 inicializa o gsKit em NTSC 640x448, envia as duas telas em uma textura CT16 256x384 e mantém stream contínuo com DualShock/touchscreen. O hash histórico `E7911DC5` corresponde exatamente a um framebuffer CT32 inteiro `0xFFFFFFFF` (98.304 pixels brancos), então a saída branca observada não foi causada pelo GS. No teste de 30 frames, os frames 1, 5 e 10 continuaram 100% brancos; depois disso o ARM9 entrou em uma enxurrada de writes CP15 e acessos de memória unmapped. O interpreter envia IRQ do ARM9 para `exceptionAddr + 0x18` e SWI para `exceptionAddr + 0x08`, portanto o BIOS9 sintético zerado não é válido para testes comerciais. O bootstrap agora detecta esse BIOS9 sintético e para com segurança após M2; M3+ com jogos requer dump BIOS9 real de 4 KiB.

O bootstrap PS2 valida PS2SDK e `host:` e agora também tenta **construir o core do NooDS sem executar frames**. Isso isola problemas de RAM/BIOS/firmware/ROM antes de envolver execução ARM9/ARM7, GPU e áudio.

Build release:

```sh
make -f Makefile.ps2
```

Build debug:

```sh
make -f Makefile.ps2 debug
```

O ELF resultante é `noods-ps2.elf`.


### Android / NetherSX2: execute o ELF diretamente

O log de teste mostra que o NetherSX2 abriu `noods-ps2-profile.elf` diretamente pelo Storage Access Framework e definiu o diretório do ELF como raiz de `host:`. Use os ELFs do artefato do CI, sem criar ISO.

Para testar no NetherSX2:

```text
noods-ps2-profile.elf
game.nds
bios9.bin
bios7.bin
firmware.bin
```

Deixe os arquivos no mesmo diretório concedido ao NetherSX2 e mantenha **Enable Host Filesystem** ativado. O ELF `noods-ps2-profile.elf` usa instrumentação nível 2 para investigar gargalos. Para comparar FPS entre versões, `noods-ps2-profile-level1.elf` reduz o overhead de instrumentação. Compare trechos equivalentes do jogo e consulte as linhas `[PS2][SUMMARY]` e `[PS2][JIT-SELFTEST]`.


### PCSX2 automatizado (ELF normal)

O [manual persistente](docs/PS2-PCSX2-LAB.md) guarda o preset e o comando
de execução **nativa**, sem `--lab`, das três variantes do CI. O launcher
lê os logs/profiler existentes e testa builds históricas sem alteração
do core. PCSX2 2.8.2 foi iniciado em Xvfb; após a correção do envio por
DMA VIF1, Instant VU1 fica desligado por padrão (EE nominal e cycle skip
zero). Use `--instant-vu1` apenas com ELFs antigos que exigem essa opção.
Os cenários de menu enviam input externo ao PCSX2 por X11; `--repeat 3`
alterna A/B e B/A e extrai medianas por janela de 60 frames quando os
checkpoints coincidem. `--require-matching-checkpoints` oferece um gate
explícito de regressão. Os dumps pessoais ficam fora do repositório.
O modo LAB_V1 é opcional.

### Teste rápido no PCSX2 com hostfs

Ative **Settings → Emulation → Enable Host Filesystem** no PCSX2 e deixe estes arquivos no diretório usado como raiz de `host:` (normalmente o diretório do ELF ao iniciar um ELF diretamente):

```text
noods-ps2.elf
game.nds
bios9.bin
bios7.bin
firmware.bin
```

O bootstrap tenta abrir por padrão:

```text
host:game.nds
host:bios9.bin
host:bios7.bin
host:firmware.bin
```

A ROM também pode ser passada explicitamente como primeiro argumento, por exemplo `host:roms/test.nds`. BIOS e firmware são verificados e, quando os três arquivos obrigatórios estão presentes, o bootstrap tenta construir o `Core`. Nenhum frame é executado ainda: isso fica isolado para o M3.

**Armazenamento e saves:** quando o ELF é iniciado de um dispositivo já
montado (por exemplo, `mass:/Apps/NooDS.elf`), o bootstrap também procura
`game.nds`, `bios9.bin`, `bios7.bin` e `firmware.bin` ao lado dele.
Argumentos relativos são resolvidos nessa pasta, e caminhos com prefixo
de dispositivo são preservados. HostFS e a opção de disco continuam
disponíveis. É possível indicar um segundo argumento com o caminho para
um arquivo `.sav` em um dispositivo gravável, por exemplo
`mass:/roms/game.nds mass:/saves/game.sav`; sem ele, o save fica junto
à ROM. O diretório deve existir e o loader precisa montar o dispositivo.
Dados alterados são gravados a cada 120 frames, fora da execução do core;
falhas deixam o save marcado para nova tentativa. Não há garantia de
escrita atômica contra desligamento, nem validação em todos os drivers
físicos; mantenha cópias dos saves importantes.

O boot direto usa um buffer reutilizável de até 20 KiB para cabeçalho e
blocos de 16 KiB dos binários ARM9/ARM7, sem reservar o executável inteiro.
ROMs DS permanecem file-backed e o cache de páginas é limitado a 2 MiB,
podendo encolher se a alocação falhar. O buffer para comandos de cartucho
pode crescer depois do boot de acordo com o bloco solicitado.


**Não marque M0/M1 como concluídos só porque o CI gerou um ELF.** M0 exige executar o ELF e ver o log no PS2/PCSX2; M1 exige confirmar uma leitura real via `host:`.


---

# README original do NooDS na base escolhida

# NooDS
A (hopefully!) speedy NDS emulator.

### Overview
The goal of NooDS is to be a fast and portable Nintendo DS emulator. It's not quite there speed-wise, but it does offer most other features that you might expect from a DS emulator. It even supports GBA backwards compatability! I'm doing this for fun and as a learning experience, and also because I'm a huge fan of the DS. It may not be a worthy competitor for the other DS emulators just yet, but I believe that I can get it there someday. If not, that's fine too; like I said, I'm just having fun!

### Downloads
NooDS is available for Linux, macOS, Windows, Switch, Vita, and Android. Automatic builds are provided via GitHub Actions; you can download them from the [releases page](https://github.com/Hydr8gon/NooDS/releases).

### Usage
NooDS doesn't provide high-level emulation of the BIOS yet, so you'll need to provide BIOS and firmware files dumped from your physical DS. The file paths can be configured in the settings. It has basic save type detection, but can easily be wrong. If you load a new game and saving doesn't work, you'll have to manually change the save type. This information can be difficult to find, so it's easier if you have working save files already present.

### Compiling for Linux or macOS
To compile on Linux or macOS, you'll need to install [wxWidgets](https://www.wxwidgets.org) and [PortAudio](http://www.portaudio.com) using your favourite package manager. You can use [Homebrew](https://brew.sh) on macOS, since there is no package manager provided by default. The command will look something like `apt install libwxgtk3.0-dev portaudio19-dev` (Ubuntu) or `brew install wxmac portaudio` (macOS). After that, you can simply run `make` in the project root directory to compile.

### Compiling for Windows
To compile on Windows, you'll need to install [MSYS2](https://www.msys2.org). Once you have that set up and running, you can install all of the packages you'll need by running `pacman -S mingw-w64-x86_64-{gcc,pkg-config,wxWidgets,portaudio,jbigkit} make`. It might also be a good idea to run `pacman -Syu` to ensure everything is up to date. After that, you can simply run `make` in the project root directory to compile.

### Compiling for Switch
To compile for the Switch, you'll need to install [devkitPro](https://devkitpro.org/wiki/Getting_Started) and the `switch-dev` package. You can then run `make -f Makefile.switch` in the project root directory to compile.

### Compiling for Vita
To compile for the Vita, you'll need to install [Vita SDK](https://vitasdk.org/). You can then run `make -f Makefile.vita` in the project root directory to compile.

### Compiling for Android
To compile for Android, the easiest way would be to use [Android Studio](https://developer.android.com/studio). You'll also need to install the [Android NDK](https://developer.android.com/studio/projects/install-ndk) for compiling native code. Alternatively, you can use the [command line tools](https://developer.android.com/studio#command-tools); use `sdkmanager` to install `build-tools`, `cmake`, `ndk-bundle`, `platform-tools`, and `platforms;android-29`, and set an `ANDROID_SDK_ROOT` environment variable to the folder containing `cmdline-tools`. You should then be able to compile by running `./gradlew assembleRelease` in the project root directory.

### References
* [GBATEK](https://problemkaputt.de/gbatek.htm) by Martin Korth - This is where most of my information came from
* [GBATEK Addendum](http://melonds.kuribo64.net/board/thread.php?id=13) by Arisotura - GBATEK isn't perfect, so some information came from here as well
* Blog Posts [1](http://melonds.kuribo64.net/comments.php?id=85), [2](http://melonds.kuribo64.net/comments.php?id=56), [3](http://melonds.kuribo64.net/comments.php?id=32), and [4](http://melonds.kuribo64.net/comments.php?id=27) by Arisotura - Great resources that detail the 3D GPU's lesser-known quirks
* [ARM Opcode Map](http://imrannazar.com/ARM-Opcode-Map) by Imran Nazar - Used to create the interpreter lookup table
* Hardware tests by me - When there's something that I can't find or want to verify, I write tests for it myself!

### Other Links
* [Hydra's Lair](https://hydr8gon.github.io/) - you can read about my progress here!
* [NooDS Discord](https://discord.gg/JbNz7y4) - here we can chat and do other fun stuff!


### Compatibilidade corrigida após o primeiro boot completo do NSMB

- SPI firmware: RDSR `0x05`, WREN `0x06` e WRDI `0x04`.
- SPI device 0: power-management básico com registradores estáveis.
- MOSAIC A/B: registrador + mosaic vertical de BG/sprites.
- VRAM vazia/desmapeada: leitura neutra e escrita ignorada, sem alterar bancos válidos.
- CP15: latches de MPU/cache e cache-maintenance como no-op no interpreter sem cache.
- I/O ARM7 reservados/ARM9-only e WiFi ainda ausentes usam stubs explícitos.
- Os stubs WiFi **não** implementam multiplayer/rede.



### Pós-boot: RTC e WiFi control space

- RTC serial completo para NDS: bit-order dos comandos, Status 1/2, data/hora, alarmes, clock-adjust e free register.
- Registradores WiFi já implementados continuam usando lógica dedicada.
- Registradores WiFi restantes usam um shadow bank de readback estável, sem stubs espalhados por jogo/endereço.
- Multiplayer/rede WiFi continua pendente; o shadow bank não finge transmissão de pacotes.


### Memória preparada para dynarec

- Fast-map direto usa carga/armazenamento nativo little-endian via `memcpy` para u8/u16/u32, evitando montar cada leitura byte a byte no hot path; hosts big-endian mantêm fallback explícito.
- Os quatro mapas diretos de 1.048.576 ponteiros foram substituídos por `SparsePageTable` de dois níveis.
- No PS2, cada mapa/CPU retém quatro páginas recentes com a respectiva `mapGeneration`, evitando repetir a consulta esparsa em fetches/transfers quentes; páginas nulas preservam MMIO/fallback e PROFILE reporta `pageHit`.
- A granularidade continua sendo 4 KiB; RAM/WRAM/TCM/VRAM e fallbacks preservam a mesma semântica.
- O core expõe `getDirectReadPage()`, `getDirectWritePage()` e `getMapGeneration()` para backends de CPU.
- `mapGeneration` permite invalidar code cache quando TCM/WRAM/VRAM são remapeados, sem acoplar o core ao PS2.


### Infraestrutura R5900 / dynarec

- [x] Profiler PS2 de baixo overhead: janela de 60 frames com custo do core/getFrame/upload/present, opcodes ARM9/ARM7, atividade do scheduler, mix ARM/Thumb, hot PCs amostrados e hit/miss de ROM.
- [x] O banner registra a HEAD exata e estado clean/dirty, tipo de build, nível do profiler, flags relevantes e versão do dynarec; o CI passa o SHA diretamente para não depender de `git` dentro do container PS2SDK.
- [x] O profiler separa draw/timing da GPU, engine 2D A/B, capture, renderer 3D e VBlank; cada classe usa amostragem independente para não sincronizar acidentalmente com o padrão periódico do scheduler.
- [x] Cada engine GPU2D agora subdivide clear, objects, text, affine, extended, large, composição/blend, output e master brightness, com contagem, média amostrada 1/64 e tempo total estimado por janela.
- [x] `drawExtended` separa bitmap direto, bitmap indexado e affine tiled, reportando setup/body exclusivos e contadores amostrados de pixels, wrap, rejeição, VRAM, palette, transparência e writes; o acumulador affine incremental elimina duas multiplicações por pixel com teste diferencial determinístico.
- [x] O profiler mede tempo bloqueado em leitura/seek da ROM e mostra `coreExIO`, chamadas, bytes, leituras curtas e piores latências por janela.
- [x] Reads físicos são classificados por origem (header, direct boot ARM9/ARM7 e cache miss), agrupados por latência/tamanho e reads acima de 25 ms geram até oito registros `IO-SLOW` por janela com offset, seek, posição e sequencialidade.
- [x] O Run 130 mediu o read-ahead de 32 KiB no NetherSX2 e mostrou uma regressão determinística: na janela crítica caiu de 78 para 62 chamadas, mas subiu de 1.248 para 1.392 KiB e de 14,81 para 18,37 s. O read-ahead foi removido; o cache voltou a ler somente as páginas de 16 KiB realmente pedidas.
- [x] Cada hot PC amostrado registra opcode atual/seguinte, modo ARM/Thumb, CPSR, valores de Rn/Rd/Rm, endereço efetivo seguro para transfers imediatos, alvo de B/BL e distância até o próximo evento; o profiler nunca relê MMIO.
- [x] PROFILE nível 2 reconstrói até 24 instruções a partir dos hot PCs somente pelo direct-map, imprime decode ARM humano, máscaras read/write, back-edge e cobertura shadow do dynarec com primeiro opcode/reason de fallback; não ativa o JIT no scheduler.
- [x] O profiler reconhece transfers ARM halfword/signed que compartilham o grupo de data-processing: no run 119, `E11190B8` decodifica como `LDRH r9,[r1,-r8]` e o snapshot de registradores aponta para `0x05000604` (palette), portanto o loop `0x020672DC` continua classificado como compute/pixel e nunca como idle.
- [x] O inner loop `extended-tiled` usa máscara para wrap nos tamanhos 128/256/512/1024 e shifts para endereços de mapa/tile, removendo divisões e módulos por pixel. Testes diferenciais cobrem coordenadas signed extremas/aleatórias e todos os pixels dos quatro tamanhos.
- [x] O `extended-tiled` reutiliza a última entrada do tile map dentro da mesma scanline; em escala 1:1, oito pixels adjacentes fazem uma leitura de tile em vez de oito. O cache preserva o caminho normal para mudança de endereço e possui teste determinístico bit-exact.
- [x] PROFILE amostra 1/64 dos acessos feitos pelo interpreter de cada CPU (direct-map/fallback, MMIO, VRAM, palette, TCM, desalinhamento e cross-page), mantém top MMIO bounded e emite uma linha `[PS2][SUMMARY]` comparável por janela.
- [x] O CI publica PROFILE nível 1 (summary/counters) e nível 2 (hot-block/GPU2D detalhado) separadamente para medir no NetherSX2 o overhead da instrumentação profunda sem confundi-lo com desempenho do RELEASE.
- [x] A fila do scheduler usa cursor estável e compactação em lotes, eliminando `vector.erase(begin())` por evento; PROFILE rotula explicitamente movimentos antigos como estimados e mede insert/pop por amostragem, compactações reais e empates FIFO para calcular `scheduler-cost` por frame. No teste de 100.000 eventos com profundidade 13, os movimentos caem para menos de 2%; microbenchmark host de 5 milhões: 79,706 ms → 36,566 ms (2,18× no mecanismo da fila).
- [x] Code cache PS2 alocado dinamicamente e alinhado a 64 bytes.
- [x] Sincronização EE D-cache/I-cache após emissão de código.
- [x] Emitter inicial R5900/MIPS para operações ALU, shifts, branches e loads/stores.
- [x] Blocos carregam `mapGeneration` para impedir uso de ponteiros diretos após remap de TCM/WRAM/VRAM.
- [x] Probe R5900 é emitido, sincronizado e executado no bootstrap sem tocar no estado emulado.
- [x] Definir ABI ARM-state ↔ backends: `CpuBackendAccess` expõe banco ativo, CPSR, próximo PC, pipeline e branch/refill sem duplicar troca de modos.
- [x] Subconjunto ARM determinístico: MOV/MVN/ADD/SUB/RSB/AND/EOR/ORR/BIC, imediatos rotacionados e barrel shifts imediatos ou controlados por registrador LSL/LSR/ASR/ROR, incluindo semântica ARM para amounts 0/>=32; RRX permanece em fallback por depender de CPSR.C.
- [x] Condições ARM EQ–AL e flags N/Z/C/V são preservadas pelo shadow emitter: operações aritméticas calculam carry/overflow e lógicas suportadas preservam o carry do shifter. No hot loop `0x020672DC–0x02067314`, essa etapa elevou a cobertura de 9/15 para 12/15.
- [x] O shadow dynarec também cobre `TST`, `TEQ`, `CMP` e `CMN` sem escrever `Rd`; o `CMP r12,r2` do loop estável `0x02066E80–0x02066E90` eleva sua cobertura de 1/5 para 2/5 instruções, com testes diferenciais de `NZCV` e preservação dos registradores.
- [x] `B` ARM condicional pode encerrar um bloco shadow e produz o próximo PC tomado/não tomado sem alterar o pipeline real; o gate diferencial compara esse PC e restaura o snapshot exato. O loop estável sobe de 2/5 para 3/5 instruções cobertas, restando somente `LDRH`/`STRH`.
- [x] `LDRH` ARM (offset imediato/registrador, pre/post-index, writeback e condição) entra no shadow dynarec por helper R5900 não-leaf. O gate aceita somente páginas ARM9 diretas e rejeita cross-page/MMIO para não duplicar efeitos de leitura; o loop estável sobe de 3/5 para 4/5 e o bloco crítico de 13/15 para 14/15, restando `STRH`.
- [x] `STRH` usa a mesma semântica portátil e um journal transacional de até 16 writes diretos: o shadow restaura os halfwords em ordem reversa inclusive em erro. O loop estável chega a 5/5 instruções reconhecidas; blocos com store ainda não executam o interpreter diferencial até esse segundo caminho também possuir rollback exato.
- [x] PROFILE nível 2 diferencia cobertura semântica de elegibilidade dinâmica: `halfDirect=Rdirect/sample,Wdirect/sample` usa os endereços amostrados dos hot PCs para mostrar quais `LDRH/STRH` podem realmente entrar no helper direto e quais ainda exigem fallback.
- [x] O `extended-tiled` retém a última página VRAM direta de tile/índice durante a scanline, evitando repetir a consulta da tabela esparsa por pixel; VRAM sobreposta/não direta preserva o fallback normal e PROFILE nível 2 reporta `pageHit` para medir o ganho no hardware.
- [x] Gate de estado real: snapshot dos 16 registradores ativos + CPSR do ARM9 é validado contra o código R5900 gerado sem alterar o estado emulado.
- [x] Blocos reais straight-line do ARM9 são compilados em uma única função R5900, indexados por PC/mapGeneration e validados em shadow state.
- [x] Gate diferencial executa o mesmo bloco no interpreter original e no R5900 gerado, compara r0-r14/CPSR e restaura o estado antes do jogo continuar.
- [ ] Ativar dynarec ARM9 no scheduler somente após o gate diferencial passar no runtime PS2/NetherSX2; ARM7 vem depois.

O código PS2 fica em `src/ps2/`; o core não inclui headers do PS2SDK. VU0/VU1, GS e SPU2 permanecem backends/accelerators separados do CPU core.


### Storage PS2

- [x] NDS ROM continua file-backed para não consumir 32 MiB de RAM.
- [x] Cache LRU de ROM de 2 MiB, páginas de 16 KiB, reutilizando buffer de transferência.
- [x] O cache é transparente ao protocolo do cartridge e serve CD/DVD, hostfs, USB, HDD ou MX4SIO através do mesmo `FILE*`.
- [x] Contadores de hit/miss são mostrados no Debug a cada 300 frames.


## Estado dos aceleradores PS2

- [x] **GS:** apresentação das duas telas e stream contínuo; double buffering, ONESHOT por frame e buffer EE alinhado para evitar tearing/frames antigos.
- [x] **PAD:** DualShock 2 + touchscreen via analógico direito/R2.
- [x] **Storage:** ROM file-backed + cache LRU de 2 MiB; mesma interface para ISO/hostfs/USB/HDD/MX4SIO.
- [x] **EE/R5900:** code cache executável, emitter inicial, ABI de CPU, probe executado e invalidação por remap prontos.
- [ ] **Dynarec ARM9:** ALU register/immediate, blocos reais e diferencial interpreter↔R5900 prontos; scheduler permanece no interpreter até validação do gate no runtime.
- [ ] **Dynarec ARM7:** vem depois do ARM9.
- [ ] **VU0/VU1:** usar apenas em geometria/conversões vetoriais onde houver ganho medido; nunca para lógica geral ARM.
- [ ] **SPU2:** backend PCM ainda pendente; o mixer NDS continua no core.
- [ ] **IOP:** avaliar offload de storage/network somente onde a sincronização não custe mais do que o ganho.

A regra é manter `src/ps2/` como backend/aceleração. O core NDS continua independente de PS2SDK e sem hacks por jogo.


### Correção de geometria e sprites no PS2

- O ELF normal utiliza as operações originais de ponto fixo 20.12 do DS.
  O backend VU1 anterior podia escrever na memória da VU0, usar endereços
  incorretos no microcódigo e devolver vértices inválidos. As consultas
  CLIPMTX/POS/BOX e os atributos de cor e textura voltam ao caminho exato.
- O cache de OAM continua habilitado, mas comporta todos os 128 objetos por
  scanline, preserva janelas OBJ, prioridades e ordem de OAM, e considera
  mosaico vertical. O caminho sem cache mantém os arrays válidos durante o
  desenho. Conversão RGB5 e brilho usam as fórmulas exatas do DS.
- A VU1 agora faz parte de todos os ELFs oficiais, com autoteste e fallback
  automático para o EE. O único lote candidato, BOX_TEST (8 vértices),
  é aceito apenas quando os produtos e somas podem ser representados
  exatamente; a calibração compara com o EE e desativa o lote se não
  houver ganho mensurável. A geometria individual permanece no EE.
  Para compilar sem VU1: `make -f Makefile.ps2 clean` seguido de
  `make -f Makefile.ps2 VU1=0`.
- A fila PS2 guarda apenas CT16: elimina a cópia RGB6 de 384 KiB por
  quadro sem mudar renderização, captura ou ordem das telas do DS.
- O perfil grava a janela mais recente em `host:noods-ps2-profile.txt`
  (se o sistema de arquivos permitir escrita), com FPS interno, tempos
  por subsistema, cobertura JIT e estado/calibração da VU1.
  No nível 2, o arquivo separado `host:noods-ps2-profile-history.txt` conserva a
  primeira janela (60 frames) e as seguintes (a cada 300 frames), limitado
  a 128 registros por sessão, sem aumentar a frequência de coleta.
  `romCopyBodyBlocks` mede entradas no meio do loop de cópia do cartucho;
  `rowCacheHits` e `uniformRows` medem o reuso de linhas de tiles e
  preenchimentos uniformes sem repetir leituras de paleta.
  O arquivo compacto mais recente continua sendo sobrescrito normalmente.
- O relatório de nível 2 também separa a calibração VU1 de matrizes
  de quatro linhas da calibração de BOX_TEST. Cada classe só continua
  usando a VU se os resultados exatos e a vantagem de tempo forem
  comprovados; o EE permanece como referência/fallback.
- A composição 2D de alpha normal usa diretamente as contribuições
  RGB5 (sem mudar o truncamento por canal) e reaproveita pares de
  cores repetidos. `alpha5`/`alphaPairHits` indicam o uso desse caminho.
- A rasterização 3D reaproveita a cor já sombreada quando os texels
  e a cor do vértice são iguais, evita interpolação de ST em polígonos
  sem textura e pula os efeitos de borda em linhas vazias. O relatório
  inclui `texelHits`, `shadeHits` e os tempos amostrados por fase.
- A ativação ARM9 tenta as verificações nos frames 2, 4, 8, 16, 32
  e 48 antes da cadência normal. Nenhum teste é dispensado.
  `enabledFrame`, `startupGateMs` e `hitch9ctx` ajudam a investigar
  travadas de boot. Os loops de polling/cache também podem retomar
  pelo meio quando o scheduler interrompeu um prefixo.

- Testes de regressão: `make -C tests test` (ordem OBJ, geometria, pixels
  renderizados, transparência e brilho, também com NOODS_PS2 no host).

### Dynarec ARM9 consolidado

- O backend ativo R5900 mantém o interpretador como referência e fallback
  para operações de sistema, MMIO, casos imprevisíveis e blocos que não
  passam pela validação diferencial.
- Suporte adicional: LDM/STM nos quatro modos de endereçamento, BLX
  imediato, CLZ, DSP ARMv5TE (saturação e multiplicação), LDRD/STRD e
  SWP/SWPB em memória direta e alinhada.
- Loops CMP/LDMIA/STMIA/B são acelerados sem depender de PCs específicos
  de jogos: todas as leituras, escritas, flags e ciclos são preservados.
  O journal também suporta as regiões espelhadas de palette e OAM.
- O cache confirma os opcodes reais antes de executar ou encadear blocos,
  inclusive após escritas DMA, e é reciclado quando fica cheio.
- O profiler informa a cobertura efetivamente executada pelo ARM9
  (instruções guest do JIT / total ARM9), não a cobertura shadow.
- Testes host: `make -C tests test`, incluindo comparação direta com
  o interpretador de DSP, memória, BLX e loops. A validação de velocidade
  e compatibilidade em hardware PS2 continua necessária.

### ARM9 gate repair and expanded ARM7 dynarec

- Signed halfword loads use the memory bus's aligned value. ARM7 LDRSH
  on an odd address sign-extends the upper byte; ARM9 sign-extends the
  aligned halfword. The boot test no longer expects an unaligned host read.
- ARM7 direct-memory ARM and Thumb stores, including block transfers and
  stack writes, can enter live execution after a successful real
  Interpreter differential with the ARM7 write journal. SWP/SWPB use
  ARM7's four-cycle timing; ARMv5-only doubleword operations stay ARM9-only.
- Stores terminate the resident chain. Writes into compiled/prefetched
  code roll back to the interpreter; the compiled opcodes are checked
  again before entry and chaining. MMIO and unsupported cases fall back.
- ARM7 cache increased to 512 KiB, with recycling, 24-instruction maximum
  blocks, 512-slot hot discovery/filter tables and a non-power-of-two
  sampling stride. PROFILE reports actual `committedWrites` on ARM7.
- Host differential regressions cover both CPUs' signed loads, ARM7
  SWP/SWPB, and ARM/Thumb scalar and block-store journals in ARM7 WRAM.

### JIT startup regression guard

The 3fcdcee boot log showed 42,996 / 37,409 ARM7 compile attempts
per 60 frames, with the second window taking 92.9 seconds. Dynamic
shadow/differential failures had been retried in the hot loop.
Both CPU backends now have a hard per-guest-frame compilation/validation
work budget (16 ARM7, 24 ARM9) that survives executable-cache recycling.
Failed dynamic states cool down for 60 guest frames before retrying.
The ARM7 hot-PC sampling and 16-instruction compile policy return to
the earlier stable settings, while retaining the new transactional stores,
SWP support, and corrected ARM9 gate. ARM7 stores use a conservative
compiled-page check instead of repeatedly scanning the full block cache.
Profile logs expose compile throttling and cooldown separately.

### Comparação reproduzível dos perfis PS2

Guarde o arquivo `noods-ps2-profile-history.txt` de cada revisão e faça
o mesmo percurso, com a mesma ROM, configurações, nível e entradas:

```sh
python3 tools/compare_ps2_profiles.py baseline.txt candidato.txt
```

A ferramenta compara apenas frames NDS presentes nos dois arquivos,
rejeita níveis diferentes e não mistura o FPS do core com o FPS do
emulador de PS2. Use nível 1 para medir desempenho e nível 2 para
investigar gargalos. As diferenças de cobertura JIT são reportadas
em pontos percentuais, não como diferença de velocidade.

Os prefixos de IRQ, fill de RAM e cache maintenance reutilizam somente
decodes de assinaturas verificadas com código vivo. O nível 2 registra
`irqDecodeReuse`, `fillDecodeReuse` e `cacheDecodeReuse`. A execução
ativa de ARM9/ARM7 continua guardada pelo interpreter e pelos prazos
originais do scheduler; MSR, exceções e trocas de banco permanecem no
interpreter. Ganhos neste lote ainda precisam de medição no hardware.

### Retenção seletiva de código e diagnose das transições

Quando o cache JIT se aproxima do limite, a arena reaproveita intervalos
sem código vivo, sem deslocar blocos. Se o espaço estiver fragmentado,
a região menos quente de 128 KiB é aposentada seletivamente. A troca
de mapa e falhas de invariantes ainda podem provocar reset integral.
O ARM7 tem 24 admissões por frame (mesma meta temporal de 6 ms), e
a emissão primária preserva um slot para a validação posterior.

O relatório inclui `codeArena` (fragmentação, bytes recuperados, blocos
aposentados e falhas) e `hitchDetail` (quotas/reclaims por CPU e estado
das janelas gráficas nos piores frames). O comparador avisa quando as
cargas de instruções ou geometria divergem; não trate essa diferença de
FPS como um ganho isolado da revisão. As otimizações 2D de janela
uniforme e cache de alpha preservam o cálculo exato de cores.

### Transições 2D: janelas, sprites e brilho

Janelas retangulares sem OBJ-window efetiva usam preenchimentos
contíguos, preservando a prioridade Win0. Edições pequenas de
OAM (até quatro sprites e 64 operações de bucket) atualizam as listas
afetadas; alterações maiores usam a reconstrução completa. Quando não
há OBJ/3D e o efeito depende apenas do topo, a composição dispensa
a camada inferior. Alpha com uma só contribuição não constrói tabela
de pares; os efeitos de brilho preservam suas truncagens originais.

Os novos contadores são `objCachePatches`, `objPatchOps`,
`rectWindowLines` e `topOnlyBrightLines` (amostrado no nível 2).
O comparador de perfis exibe os tempos individuais A/B. Os testes
portáteis comparam janelas, OAM e scanlines com caminhos de referência;
desempenho no hardware ainda deve ser medido.

### Emissão de código em emuladores aninhados

A arena JIT prefere o trecho do cache ainda não comprometido antes
de reusar intervalos antigos. A marca de emissão permanece nos resets
lógicos; a política não amplia os caches nem muda a validação.
`codeArena` informa `virginBytes`, `reusedBytesTotal` (acumulado)
e a duração do recolhimento (`reclaimMs`, `maxReclaimMs`,
incluída em compileMs). A diferença de recompilação no ARMSX2
precisa de confirmação em testes equivalentes.

### Prefixos de espera e composição 2D agrupada

Quando o filtro JIT guardou um mínimo de ciclos de um bloco maior,
um prefixo de polling RAM válido ou de cache-walk pode ser oferecido
novamente dentro do mesmo prazo. A assinatura e o pipeline vivos são
verificados; o backend mantém todas as verificações e o quantum original.
`shortBudget` conta essas novas ofertas (não é uma contagem de execuções).

Em composição de texto 2D, quatro pixels com os mesmos IDs de camada
podem compartilhar a decisão alpha, desde que a janela permita efeitos e
não haja 3D nem OBJ no topo do grupo. Pares de cores idênticos reutilizam
um único resultado. Grupos mistos continuam escalares; as caches de tile
privilegiam o último acesso e permitem flip de linhas uniformes.
`uniformActionGroups` e `uniformColorGroups` são contadores amostrados
no nível 2. Ganhos reais devem ser verificados no próximo perfil.

### Cobertura OBJ e janelas

Linhas em que a janela já desabilita todos os OBJ normais dispensam
a consulta às listas de OAM, desde que não exista OBJ-window efetiva.
Em linhas parcialmente mascaradas com pelo menos 16 sprites normais,
o bitmap de cobertura inclui a visibilidade da janela antes da fase
normal de desenho. Assim, spans inteiramente ocultos são rejeitados
antes de ler VRAM ou calcular coordenadas affine. A máscara de
OBJ-window é concluída antes desse passo. `objMaskSkipLines` e
`objWindowCoverageLines` permitem medir o uso das duas otimizações.
