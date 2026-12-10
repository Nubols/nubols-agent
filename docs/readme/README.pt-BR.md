<div align="center">

# Nubols

### Agentes poderosos. Consumo enxuto.

Um runtime compacto de agentes em C++, com sessões persistentes, delegação assíncrona, ferramentas e automação.<br>
Trabalhe no terminal, use o aplicativo desktop ou desenvolva sobre a API HTTP. Sem um plano de controle obrigatório.

[![Versão](https://img.shields.io/github/v/release/Nubols/nubols-agent?label=release&color=6366f1)](https://github.com/Nubols/nubols-agent/releases/latest)
[![Licença MIT](https://img.shields.io/badge/license-MIT-6366f1)](../../LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-6366f1)](../architecture/README.md)
[![Medições de recursos](https://img.shields.io/badge/performance-measured-6366f1)](../reliability.md)

[English](../../README.md) · [Español](README.es.md) · **Português (Brasil)** · [简体中文](README.zh-CN.md)

[Site](https://nubols.com) · [Primeiros passos](#primeiros-passos) · [Desktop](https://github.com/Nubols/nubols-desktop) · [Documentação](https://nubols.com/docs) · [Desempenho](#enxuto-por-projeto-medido-na-prática) · [Cloud](https://nubols.com/cloud)

</div>

<p align="center">
  <a href="https://github.com/Nubols/nubols-desktop">
    <img src="../assets/nubols-desktop.png" alt="Nubols Desktop: barra lateral de sessões, seletor de modelos e campo de mensagem na interface compartilhada do espaço de trabalho" width="900">
  </a>
</p>

<p align="center"><strong>Um runtime. Interfaces no terminal, no desktop e na nuvem.</strong></p>

## Enxuto por projeto. Medido na prática.

O Nubols implementa o ciclo do agente, as ferramentas, o contexto e o armazenamento
de sessões em C++17 nativo. Não é apenas uma interface gráfica para outra CLI de
programação. O runtime local não precisa de conta Nubols, Node.js, Python, Redis
nem servidor de banco de dados. As integrações com provedores compatíveis e as
ferramentas opcionais têm suas próprias dependências e condições de acesso.

| Carga de trabalho registrada no Linux | Memória do runtime / cobertura |
| --- | --- |
| Teste prolongado no terminal com uso de ferramentas | **18.7–20.9 MiB** de RSS após aquecimento e liberação de memória |
| Teste prolongado via HTTP com uso de ferramentas | **20.9–27.5 MiB** de RSS após aquecimento e liberação de memória |
| Validação combinada dos testes prolongados | **960 turnos com uso de ferramentas em 48 ciclos** |

Estes são os [resultados registrados em 2026-10-10](../reliability.md#local-result-2026-10-10),
não um limite universal de memória nem um benchmark de todas as versões atuais.
O RSS corresponde ao processo do runtime, inclui páginas compartilhadas e exclui
processos auxiliares, servidores de modelos e TLS. Os testes validam ferramentas
reais, histórico e uso contra um provedor local determinístico — não a qualidade
das decisões do modelo.

A [suíte de profiling](../../profiling/docs/benchmarking.md) também exercita sessões
simultâneas, hooks, contextos longos, respostas grandes, leitores lentos e criação
e encerramento frequentes de sessões. Ela registra a sobreposição real de chamadas
a provedores, a identidade do binário e verificações de regressão, em vez de tratar
a concorrência solicitada como concorrência efetivamente alcançada.

## Recursos sem complicação

| Recurso | O que está incluído |
| --- | --- |
| **Escolha seu modelo** | APIs de nuvem compatíveis, endpoints compatíveis, modelos locais do Ollama e formas documentadas de autenticação pelo ChatGPT / Claude Code. [Provedores →](../models.md) |
| **Delegue sem bloquear** | Subagentes assíncronos com contexto próprio, modelos selecionáveis, relatórios de progresso, cancelamento e trabalho retomável. Por padrão, os subagentes compartilham o diretório de trabalho — não usam worktrees isoladas. [Subagentes →](../subagents.md) |
| **Use ferramentas de verdade** | Leituras de arquivos com limites, edições exatas, busca, terminais interativos persistentes e avisos de conclusão em segundo plano. [Arquivos →](../files.md) · [Terminais →](../terminals.md) |
| **Amplie quando precisar** | MCP, skills, regras por escopo, perfis de agentes e gatilhos por agendamento, arquivo, webhook ou Telegram. Hooks de eventos precisam de um processo em execução. [Recursos →](../skills-commands-rules.md) · [Automação →](../automation.md) |
| **Mantenha o controle** | Permissões de ferramentas, restrições de escrita nas configurações Linux compatíveis, revisão/reversão de edições rastreadas e controles de uso e orçamento. São limites distintos, não isolamento total. [Permissões →](../permissions.md) · [Configuração →](../config.md) |
| **Preserve seu trabalho** | Histórico persistente de sessões e checkpoints de respostas em streaming, com comportamento documentado em caso de falha e reinicialização. A recuperação não desfaz efeitos externos nem reexecuta automaticamente ferramentas interrompidas. [Recuperação →](../recovery.md) |

## Um motor, várias formas de trabalhar

```sh
nubols                                      # Interactive terminal
nubols --batch "Inspect this project and run its tests."  # Scripts and jobs
nubols --serve                              # Authenticated HTTP / SSE API
```

Por padrão, o servidor escuta apenas na interface de loopback; o uso comum no
terminal não abre uma porta HTTP. Consulte o [guia da API e de autenticação](../api.md)
antes de implantar o servidor para acesso remoto.

- **Terminal e modo batch:** trabalhe localmente, via SSH ou em scripts com resultados estruturados.
- **[Desktop](https://github.com/Nubols/nubols-desktop):** chat, arquivos, terminais, revisão de alterações e uso em um aplicativo Tauri.
- **[Cloud](https://nubols.com/cloud):** espaços de trabalho Linux persistentes e gerenciados, com o mesmo runtime e a interface compartilhada. Opcional, não necessário para uso local; os dados locais e os hospedados permanecem separados.

## Primeiros passos

**Linux x86_64 · Windows via WSL 2 · macOS experimental**

Instale no Linux ou no Ubuntu dentro do WSL 2:

```sh
curl -fsSL https://nubols.com/install.sh | bash
nubols
```

Execute `/auth` para conectar um provedor e depois `/models` para escolher um modelo. Experimente:

> Inspecione este projeto e explique como executar os testes. Não edite arquivos.

Os serviços de modelos podem cobrar separadamente. A inferência local com Ollama
requer servidor e recursos computacionais próprios. Execute `nubols doctor` para
diagnosticar a configuração; `nubols update` atualiza as cópias gerenciadas pelo
instalador. Abra um novo terminal se o comando `nubols` não for encontrado.

<details>
<summary><strong>Instalação no Windows</strong></summary>

Execute no PowerShell. Isso instala o programa na sua distribuição WSL padrão e
adiciona um comando `nubols` no Windows que o executa ali, na pasta atual:

```powershell
irm https://nubols.com/install.ps1 | iex
```

O Agent não é um executável nativo do Windows. Consulte a [instalação](../installation.md)
para ver os pré-requisitos e outras plataformas.

</details>

<details>
<summary><strong>Compilação a partir do código-fonte</strong></summary>

No Ubuntu/Debian:

```sh
sudo apt-get install -y build-essential make libcurl4-openssl-dev libssl-dev git ca-certificates
make -j2 nubols
./nubols
```

A versão oficial compatível com Linux usa vinculação dinâmica às bibliotecas da
distribuição e precisa de certificados de CA, Bash para as ferramentas de shell e
Git para as edições rastreadas. Não é um executável totalmente estático. Consulte o
[contrato de compatibilidade dos artefatos](../linux-compatibility.md).
O suporte ao macOS é experimental; Windows nativo não é compatível.

</details>

### Contêineres — distribuição planejada

Imagens públicas prontas para uso estão **planejadas, não são publicadas por esta alteração**.
A proposta começa com o GitHub Container Registry, versões imutáveis, execução sem
root e estado persistente. Navegadores e CLIs de provedores continuam opcionais.
Consulte o [plano de distribuição em contêineres](../development/container-distribution.md)
para conhecer o escopo e os critérios de liberação. Nenhum comando para baixar
uma imagem do registro é prometido antes de sua publicação e qualificação.
A hospedagem gerenciada continua sendo uma oferta separada.

## Engenharia que você pode examinar

- **[Validação de falhas e testes prolongados](../reliability.md):** desconexões de provedores/MCP, falhas de armazenamento, cancelamento, escritas simultâneas e reinicialização após um turno interrompido.
- **[Ferramentas de desempenho](../../profiling/README.md):** cargas de trabalho offline reproduzíveis, medições nativas de recursos e comparações de regressão.
- **[Compatibilidade com Linux](../linux-compatibility.md):** qualificação de userland/kernel, ABI, instalador, atualização e reversão para o artefato exato.
- **[Arquitetura](../architecture/README.md) e [API do runtime](../api.md):** entenda os limites antes de integrar.

São testes de engenharia com escopo definido, não uma promessa de cobertura de
todos os modos de falha, plataformas ou provedores reais. Cada versão precisa de
sua própria qualificação.

## Explore e contribua

[Documentação](https://nubols.com/docs) · [Perfis de agentes](../agents.md) · [MCP](../mcp.md) · [Modo batch](../batch.md) · [Como contribuir](../../CONTRIBUTING.md) · [Segurança](../../SECURITY.md)

Este repositório mantém o runtime, a TUI e a API.
O [Nubols UI](https://github.com/Nubols/nubols-frontend) mantém a interface reutilizável;
o [Nubols Desktop](https://github.com/Nubols/nubols-desktop) mantém a integração nativa.
As traduções do README não implicam suporte ao idioma no aplicativo; consulte a
[manutenção das traduções](README.md).

## Licença

[MIT](../../LICENSE). As dependências incluídas mantêm suas próprias licenças;
consulte os [avisos de terceiros](../../THIRD_PARTY_NOTICES.md). Serviços de modelos,
ferramentas opcionais e hospedagem gerenciada têm termos separados.
