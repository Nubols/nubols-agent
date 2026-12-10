<!-- Traducción del README.md canónico en inglés, en la raíz del repositorio. -->

<div align="center">

# Nubols

### Agentes de verdad. Consumo mínimo.

Un entorno de ejecución compacto para agentes, escrito en C++, con sesiones persistentes, delegación asíncrona, herramientas y automatización.<br>
Trabaja desde la terminal, usa la aplicación de escritorio o crea sobre la API HTTP. Sin un plano de control obligatorio.

[![Versión](https://img.shields.io/github/v/release/Nubols/nubols-agent?label=release&color=6366f1)](https://github.com/Nubols/nubols-agent/releases/latest)
[![Licencia MIT](https://img.shields.io/badge/license-MIT-6366f1)](../../LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-6366f1)](../architecture/README.md)
[![Mediciones de recursos](https://img.shields.io/badge/performance-measured-6366f1)](../reliability.md)

[English](../../README.md) · **Español** · [Português (Brasil)](README.pt-BR.md) · [简体中文](README.zh-CN.md)

[Sitio web](https://nubols.com) · [Primeros pasos](#primeros-pasos) · [Escritorio](https://github.com/Nubols/nubols-desktop) · [Documentación](https://nubols.com/docs) · [Rendimiento](#pequeño-por-diseño-medido-en-la-práctica) · [Nube](https://nubols.com/cloud)

</div>

<p align="center">
  <a href="https://github.com/Nubols/nubols-desktop">
    <img src="../assets/nubols-desktop.png" alt="Nubols Desktop: barra lateral de sesiones, selector de modelos y editor de mensajes en la interfaz compartida del espacio de trabajo" width="900">
  </a>
</p>

<p align="center"><strong>Un solo motor. Interfaces de terminal, escritorio y alojadas.</strong></p>

## Pequeño por diseño. Medido en la práctica.

Nubols implementa el bucle del agente, las herramientas, el contexto y el almacenamiento de sesiones en C++17 nativo.
No es una mera interfaz gráfica sobre otra CLI de programación. El entorno de ejecución local
no necesita una cuenta de Nubols, Node.js, Python, Redis ni un servidor de bases de datos. Los
puentes de conexión con proveedores compatibles y las herramientas opcionales tienen sus propias dependencias y condiciones de acceso.

| Carga de trabajo registrada en Linux | Memoria del entorno de ejecución / cobertura |
| --- | --- |
| Prueba prolongada de terminal con uso de herramientas | **18.7–20.9 MiB** de RSS tras el calentamiento y la liberación de memoria |
| Prueba prolongada de HTTP con uso de herramientas | **20.9–27.5 MiB** de RSS tras el calentamiento y la liberación de memoria |
| Validación combinada de pruebas prolongadas | **960 turnos con uso de herramientas en 48 ciclos** |

Estos son los [resultados registrados el 2026-10-10](../reliability.md#local-result-2026-10-10),
no un límite universal de memoria ni una evaluación comparativa de todas las versiones actuales. El RSS
corresponde al proceso del entorno de ejecución, incluye páginas compartidas y excluye procesos auxiliares,
servidores de modelos y TLS. Las pruebas validan herramientas reales, historial y consumo frente a
un proveedor local determinista, no la calidad de las decisiones del modelo.

El [conjunto de pruebas de perfilado](../../profiling/docs/benchmarking.md) también ejercita sesiones
concurrentes, hooks, contextos largos, respuestas grandes, lectores lentos y creación y cierre frecuentes de sesiones.
Registra el solapamiento real de proveedores, la identidad del binario y las comprobaciones de regresión, en lugar
de dar por hecho que la concurrencia solicitada es la realmente alcanzada.

## Potente sin complicaciones

| Capacidad | Qué incluye |
| --- | --- |
| **Elige tu modelo** | API de nube compatibles, endpoints compatibles, modelos locales de Ollama y métodos documentados de inicio de sesión con ChatGPT / Claude Code. [Proveedores →](../models.md) |
| **Delega sin bloquear** | Subagentes asíncronos con contexto independiente, modelos seleccionables, informes de progreso, cancelación y trabajo reanudable. Por defecto, comparten el directorio de trabajo; no usan worktrees aislados. [Subagentes →](../subagents.md) |
| **Usa herramientas reales** | Lecturas de archivos acotadas, ediciones exactas, búsqueda, terminales interactivas persistentes y avisos de finalización en segundo plano. [Archivos →](../files.md) · [Terminales →](../terminals.md) |
| **Amplía cuando lo necesites** | MCP, skills, reglas con ámbito definido, perfiles de agentes y activadores programados, de archivos, webhooks o Telegram. Los hooks de eventos necesitan un proceso en ejecución. [Capacidades →](../skills-commands-rules.md) · [Automatización →](../automation.md) |
| **Mantén el control** | Permisos de herramientas, confinamiento de escritura en los entornos Linux compatibles, revisión y reversión de ediciones registradas, y controles de consumo y presupuesto. Son límites distintos, no un aislamiento absoluto. [Permisos →](../permissions.md) · [Configuración →](../config.md) |
| **Conserva tu trabajo** | Historial de sesiones persistente y puntos de control de respuestas en streaming, con un comportamiento documentado ante fallos y reinicios. La recuperación no revierte los efectos externos ni vuelve a ejecutar automáticamente las herramientas interrumpidas. [Recuperación →](../recovery.md) |

## Un motor, varias formas de trabajar

```sh
nubols                                      # Terminal interactiva
nubols --batch "Inspect this project and run its tests."  # Scripts y tareas
nubols --serve                              # API HTTP / SSE autenticada
```

De forma predeterminada, el servidor escucha en la interfaz de loopback; el uso normal de la terminal no abre ningún
puerto de escucha HTTP. Consulta la [guía de API y autenticación](../api.md) antes de desplegarlo para acceso remoto.

- **Terminal y modo por lotes:** trabaja en local, por SSH o desde scripts con resultados estructurados.
- **[Escritorio](https://github.com/Nubols/nubols-desktop):** chat, archivos, terminales, revisión de cambios y consumo en una aplicación Tauri.
- **[Nube](https://nubols.com/cloud):** espacios de trabajo Linux persistentes y gestionados que usan el mismo motor y la interfaz compartida. Es opcional y no hace falta para el uso local; los datos locales y los alojados permanecen separados.

## Primeros pasos

**Linux x86_64 · Windows mediante WSL 2 · macOS experimental**

Instala en Linux o en Ubuntu dentro de WSL 2:

```sh
curl -fsSL https://nubols.com/install.sh | bash
nubols
```

Ejecuta `/auth` para conectar un proveedor y después `/models` para elegir un modelo. Prueba con:

> Inspecciona este proyecto y explica cómo ejecutar sus pruebas. No edites archivos.

Los servicios de modelos pueden tener costes aparte. La inferencia local con Ollama requiere su propio
servidor y recursos de cómputo. Ejecuta `nubols doctor` para diagnosticar la configuración; `nubols update`
actualiza las copias gestionadas por el instalador. Abre una terminal nueva si no se encuentra `nubols`.

<details>
<summary><strong>Instalación en Windows</strong></summary>

Ejecuta lo siguiente en PowerShell. Se instala en tu distribución predeterminada de WSL y añade un
comando `nubols` de Windows que se ejecuta allí, en la carpeta actual:

```powershell
irm https://nubols.com/install.ps1 | iex
```

El agente no es un ejecutable nativo de Windows. Consulta la [guía de instalación](../installation.md)
para ver los requisitos previos y otras plataformas.

</details>

<details>
<summary><strong>Compilar desde el código fuente</strong></summary>

En Ubuntu/Debian:

```sh
sudo apt-get install -y build-essential make libcurl4-openssl-dev libssl-dev git ca-certificates
make -j2 nubols
./nubols
```

La versión oficial para Linux enlaza dinámicamente las bibliotecas de la distribución y necesita certificados
CA, Bash para las herramientas de shell y Git para registrar ediciones. No es un ejecutable completamente
estático. Consulta el [contrato de compatibilidad de los artefactos](../linux-compatibility.md).
macOS es experimental; Windows nativo no está soportado.

</details>

### Contenedores: distribución prevista

Las imágenes públicas listas para ejecutar están **previstas; este cambio no las publica**.
La propuesta parte de GitHub Container Registry, versiones inmutables,
ejecución sin privilegios de root y estado persistente. Los navegadores y las CLI de proveedores siguen siendo opcionales.
Consulta el [plan de distribución de contenedores](../development/container-distribution.md)
para conocer el alcance y los criterios de publicación. No se promete ningún comando de descarga desde un registro hasta que se publique
una imagen y se valide. El alojamiento gestionado sigue siendo una oferta independiente.

## Ingeniería que puedes examinar

- **[Validación de fallos y pruebas prolongadas](../reliability.md):** desconexiones de proveedores/MCP, fallos de almacenamiento, cancelación, escrituras concurrentes y reinicio tras un turno interrumpido.
- **[Herramientas de rendimiento](../../profiling/README.md):** cargas de trabajo reproducibles sin conexión, mediciones de recursos nativos y comparaciones de regresión.
- **[Compatibilidad con Linux](../linux-compatibility.md):** validación del artefacto exacto respecto al espacio de usuario/kernel, ABI, instalador, actualización y reversión.
- **[Arquitectura](../architecture/README.md) y [API del entorno de ejecución](../api.md):** conoce los límites antes de integrar.

Estas son pruebas de ingeniería de alcance definido, no una promesa de cobertura de todos los tipos de fallo,
plataformas o proveedores en producción. Cada versión necesita su propia validación.

## Explora y contribuye

[Documentación](https://nubols.com/docs) · [Perfiles de agentes](../agents.md) · [MCP](../mcp.md) · [Modo por lotes](../batch.md) · [Contribuir](../../CONTRIBUTING.md) · [Seguridad](../../SECURITY.md)

Este repositorio contiene el entorno de ejecución, la TUI y la API.
[Nubols UI](https://github.com/Nubols/nubols-frontend) contiene la interfaz reutilizable;
[Nubols Desktop](https://github.com/Nubols/nubols-desktop), la integración nativa.
Las traducciones del README no implican que la aplicación esté disponible en esos idiomas; consulta el
[mantenimiento de las traducciones](README.md).

## Licencia

[MIT](../../LICENSE). Las dependencias incluidas conservan sus propias licencias; consulta los
[avisos de terceros](../../THIRD_PARTY_NOTICES.md). Los servicios de modelos, las herramientas opcionales y
el alojamiento gestionado tienen condiciones independientes.
