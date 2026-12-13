# Script Latency Fix LE

Backport 32-bit (x86) do **Script Latency Fix NG** para **Skyrim Legendary Edition (SLE / Oldrim 1.9.32.0, SKSE 1.7.3)**, com otimizações extras pensadas para PCs mais fracos.

## O que este projeto faz

- **`NoStackDumps`**: impede que o motor congele todos os scripts para despejar pilhas no log quando o Papyrus fica sobrecarregado (uma das maiores causas de travamentos de vários segundos em PCs mais fracos).
- **`Rollover`**: reaproveita o tempo não utilizado das outras fatias do `VM::Update` para esvaziar a fila de mensagens latentes no mesmo frame.
- **`AdaptiveBudget` *(Novo para SLE)***: em PCs mais fracos (FPS baixo), o orçamento padrão do Papyrus (`1.2 ms`) não acompanha a fila. Quando a fila continua cheia após o `Rollover`, o plugin concede uma fatia extra limitada (`MaxExtraBudgetMS`, padrão `1.5 ms`) para impedir acúmulo de atraso sem derrubar o FPS.
- **`ErrorSkipFormat`**: evita formatar textos de erro/trace quando `bEnableLogging` está desligado e não há listeners de log.
- **`FastMode`**: portado para ABI 32-bit (`__thiscall` / `__fastcall`, vtables de 4 bytes, hooks `E8`/`E9` de 5 bytes) usando a tabela completa de 491+ funções auditadas em `natives.tsv`.

## Compilação automática no GitHub (GitHub Actions)

Este repositório já inclui `.github/workflows/build.yml` configurado para compilar automaticamente com **Visual Studio 2022 (MSVC x86 32-bit)**:

1. Crie um repositório no GitHub e envie todos os arquivos deste zip (incluindo a pasta `.github`).
2. Vá na aba **Actions** do seu repositório no GitHub.
3. O workflow **Build ScriptLatencyFixLE (x86)** será executado automaticamente a cada push (ou manualmente via **Run workflow**).
4. Ao terminar, baixe o artefato **`ScriptLatencyFixLE-Release.zip`**, que já vem pronto para instalar no Mod Organizer 2 / Vortex (`SKSE/Plugins/ScriptLatencyFixLE.dll`, `.pdb`, `.ini` e `_Addresses.ini`).

## Nota importante sobre endereços (`TESV.exe 1.9.32.0`)

Diferente do SSE (64-bit), o `TESV.exe` (32-bit, versão `1.9.32.0`) possui endereços e offsets próprios. Por segurança, o plugin **nunca escreve em memória sem verificar os bytes esperados** — qualquer endereço ainda em `0x0` é ignorado com segurança e registrado em `Documents\My Games\Skyrim\SKSE\ScriptLatencyFixLE.log`.

Você pode preencher ou atualizar qualquer RVA/offset diretamente em **`SKSE/Plugins/ScriptLatencyFixLE_Addresses.ini`** (sem precisar recompilar) ou em `src/Versions.cpp`. Veja **`PORTING_SLE.md`** para o guia técnico de verificação no `TESV.exe`.

## Licença

GPL-3.0-or-later (`LICENSE.txt`).
