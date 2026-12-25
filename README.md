# Tubo

Navegador mínimo y rápido de YouTube **de una sola ventana** sin Chromium, escrito en [Blood](https://bloodlang.dev) con interfaz nativa (`pkg/ui`).
Busca videos directo por YouTube InnerTube (con fallback a `yt-dlp`), baja miniaturas con un pool WinHTTP keep-alive y reproduce el video con `mpv` **embebido directamente dentro de la misma ventana** (`--wid` + recorte transparente en DirectComposition). Sin WebView, sin Electron, sin navegador, sin ventana aparte.

## Qué hace

- **Una sola ventana real**: el video de `mpv` (D3D11 + `hwdec=auto-safe`) se embebe en un `HWND` hijo dentro de `Tubo` a través de un recorte transparente (`alpha = 0`) en la capa DirectComposition de `pkg/ui`. Nunca abre una segunda ventana.
- **Reproductor y logo estilo YouTube**:
  - Logo propio de Tubo (píldora roja `#ff0033` + triángulo blanco) en el encabezado, en la pantalla inicial y como icono `HICON` de ventana/barra de tareas.
  - Vista **Watch** idéntica a YouTube: video 16:9 (click = pausa, doble click = pantalla completa), barra de progreso roja con **hover/arrastre fluido** (no congela ni corta el video; seek exacto al soltar) y **miniatura flotante real (`160×90`) de YouTube Storyboards** con el tiempo exacto, iconos vectoriales (`Play`/`Pause`, `Siguiente`, `Volumen` con slider **0–150 %** y marca en 100 % / mute), tiempo `0:03 / 3:33` o `EN VIVO`, `-10`/`+10`, **menú de Configuración estilo YouTube (`⚙`)** (Velocidad `0.25x..2x`, Calidad `1440p` / `1080p` / `720p` / `480p` / `360p` / `Solo Audio` preservando el segundo actual, Subtítulos CC, **Audio reforzado `+6 dB`** y Repetir video), **modo Teatro**, **Picture-in-Picture (PiP)** flotante sin bordes (solo el video, siempre arriba, arrastrable y redimensionable), **pantalla completa real** (`Esc` para salir), bloque de info con avatar + `Favorito` + `Copiar enlace` + `Inicio`, y panel lateral **"A continuación"**.
  - **Audio al nivel del navegador**: `--ao=wasapi`, `--volume-max=200`, filtro `lavfi=[volume=6dB,alimiter=limit=0.95:level=0]` (activo por defecto, toggleable en `⚙`) y volumen persistente en `history.json`.
  - **Redimensionamiento en caliente**: subclass Win32 no modal (`GWLP_WNDPROC`) que redimensiona la ventana y el `HWND` del video en tiempo real sin esperar a soltar el mouse.
  - Al volver a resultados mientras reproduce, muestra una **mini-barra** al pie con botón **Ver**.
- **Búsqueda asíncrona instantánea**: WinHTTP nativo con gzip/deflate + keep-alive contra YouTube InnerTube (`/youtubei/v1/search`) en hilo de fondo (sin congelar la UI). Fallback automático a `yt-dlp` oculto (`CREATE_NO_WINDOW`).
- **Caché en memoria, paginación y URLs directas**: LRU de 16 búsquedas (0 ms), botón **"Cargar más resultados"**, y reproducción inmediata al pegar una URL de YouTube (`watch?v=`, `youtu.be/`, `shorts/`, `live/`, `embed/`, `m.`, `music.`).
- **Miniaturas optimizadas**: pool de 4 workers WinHTTP keep-alive con escritura atómica (`.tmp -> .jpg`), decodificación priorizada por el viewport visible (`pkg/image`, 240×135) y poda automática en segundo plano (máx. 250 archivos en `%TEMP%\tubo-thumbs`).
- **Historial persistente, reanudación y Favoritos**:
  - Guardado en `%LOCALAPPDATA%\tubo\history.json` (retrocompatible con versiones anteriores).
  - **Vistos**: hasta **50 videos** con acceso rápido desde **Inicio** y la pestaña **`Vistos`**, barra roja de progreso sobre la miniatura, **reanudación automática** desde el segundo guardado (cada ~5 s; se limpia al pasar el 92 %), quitar individual (`×`) y `Limpiar historial`.
  - **Favoritos**: estrella `★` / `☆` en modo **Watch**, tarjetas de **Inicio**, filas de búsqueda, **Vistos**, **Sugerencias** y sidebar **"A continuación"**, más pestaña dedicada **`Favoritos`** (hasta 200 videos).
- **Sugerencias interesantes y relacionados reales**:
  - Al reproducir cualquier video (incluida una URL pegada), consulta **`/youtubei/v1/next`** de forma asíncrona para resolver el **título, canal y vistas reales** (guardándolos en historial/favoritos) y poblar el panel lateral **"A continuación"** con videos relacionados reales (`lockupViewModel` + fallback `compactVideoRenderer`, con selector `Relacionados` / `Resultados`).
  - **Inicio** carga automáticamente **"Sugerencias interesantes para vos"** (personalizadas vía `/next` a partir de tus favoritos/vistos o temas curados de respaldo, filtrando lo ya visto).
  - Pestaña **`Sugerencias`** con 6 temas curados (`Para vos`, `Documentales`, `Ciencia y Tech`, `Música y Focus`, `Historia y Filosofía`, `Interesante hoy`), caché en memoria por tema y botón `↻` para rotar sugerencias.

## Requisitos

- Windows 10/11 x64.
- [mpv](https://mpv.io) en `bin\mpv\mpv.exe` (o variable `TUBO_MPV`, o en `PATH`).
- Opcional: [yt-dlp](https://github.com/yt-dlp/yt-dlp) en `PATH` (o `TUBO_YTDLP`) para reproducción en `mpv` y fallback de búsqueda.
- Opcional: `ffmpeg` en `PATH` (o `TUBO_FFMPEG`) para 1080p/1440p; sin él usa 720p muxed.

## Estructura

| Ruta | Qué es |
| --- | --- |
| `pkg/tubo/core.blood` | Modelos y lógica pura: `Video`, parsers InnerTube `/search` y `/next` (`lockupViewModel` + `compactVideoRenderer`) + `yt-dlp`, `extract_video_id`, `clean_title` O(N), `normalize_spaces`/`first_char`/`json_escape` UTF-8 seguros, `SuggestTopic`, `filter_unwatched`, `Quality`, `History` (50 vistos + reanudación + 200 favoritos + decode legacy), `format_time`. |
| `pkg/tubo/core_tests.blood` | 21 tests unitarios puros (corren en WSL). |
| `pkg/tubo/win_tubo.c` / `win.blood` | Capa nativa Windows: canales WinHTTP async independientes para `/search`, `/next` (relacionados + metadata) y sugerencias, fallback `yt-dlp`, pool de 4 workers de miniaturas + prune, IPC bidireccional + poller de estado, `proc_alive`/`proc_kill`, portapapeles. |
| `pkg/tubo/yt.blood` | Resolución de herramientas, historial JSON, comandos IPC, `switch_video`/`play` con `--start` para reanudación, `stop`. |
| `pkg/tubo/thumbs.blood` | Decodificar y reescalar miniaturas con `pkg/image`. |
| `pkg/app/main.blood` | UI nativa (`pkg/ui`) con caché global de miniaturas por ID, tabs (`Inicio`, `Resultados`, `Vistos`, `Favoritos`, `Sugerencias`), Watch view con `Favorito` y sidebar `Relacionados`/`Resultados`. |
| `scripts/build-win.cmd` | Compila `build\Tubo.exe` (`--release --opt s --lto thin`, GUI subsystem). |
| `scripts/wsl.sh` | `check`/`test` en WSL (copia a `~/tubo`). |

## Compilar y probar

```cmd
scripts\build-win.cmd
```

```sh
wsl -d archlinux -- sh /mnt/g/Proyectos/_herramientas/tubo/scripts/wsl.sh test
```

## Medición (misma máquina)

- `build\Tubo.exe`: **2,72 MB** (antes 2,45 MB, GUI subsystem).
- CPU en reposo: **0 %** de 1 núcleo | RAM working set: **102,8 MB** (antes ~105 MB) | Handles: 436.
- Búsqueda: antes `yt-dlp` síncrono **2.255 ms** bloqueando la UI; ahora InnerTube HTTPS en hilo de fondo (**~647 ms** warm sin gzip, menos con gzip/keep-alive, **0 ms** de bloqueo en UI, **0 ms** en caché).
- Liveness de `mpv`: antes `tasklist.exe` cada 1 s; ahora `WaitForSingleObject(0)` (~5 µs).
- Tests: **21/21 PASS**.
