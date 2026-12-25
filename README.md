# Tubo

Navegador mínimo y rápido de YouTube sin Chromium, escrito en [Blood](https://bloodlang.dev) con interfaz nativa (`pkg/ui`).
Busca videos directo por YouTube InnerTube (con fallback a `yt-dlp`), baja miniaturas con un pool WinHTTP keep-alive y los reproduce en `mpv`. Sin WebView, sin Electron, sin navegador.

## Qué hace

- **Búsqueda asíncrona instantánea**: WinHTTP nativo con gzip/deflate + keep-alive contra YouTube InnerTube (`/youtubei/v1/search`) en hilo de fondo (sin congelar la UI). Si no hay respuesta o falla, cae automáticamente a `yt-dlp` oculto (`CREATE_NO_WINDOW`).
- **Caché en memoria y paginación**: re-búsquedas instantáneas (0 ms, LRU de 16 consultas) y botón **"Cargar más resultados"** usando tokens de continuación.
- **Cancelación y URLs directas**: botón **Cancelar** / `Esc` mientras busca; pegar una URL de YouTube (`watch?v=`, `youtu.be/`, `shorts/`, `live/`, `embed/`, `m.`, `music.`) la reproduce al instante.
- **Lista rica y redimensionable**: ventana redimensionable, miniatura con badge de duración o **EN VIVO**, título limpio sin emojis (O(N) en un paso), meta precalculada, botón **Copiar** URL al portapapeles, barra de scroll clickeable, y navegación con `↑ ↓`, `RePág/AvPág`, `Enter` y `Esc`.
- **Miniaturas optimizadas**: pool de 4 workers WinHTTP keep-alive con escritura atómica (`.tmp -> .jpg`), decodificación priorizada por el viewport visible (`pkg/image`, 240×135) y poda automática en segundo plano (máx. 250 archivos en `%TEMP%\tubo-thumbs`).
- **Calidad y modo Audio**: selector cíclico `1080p` / `720p` / `1440p` / `Audio` (persistido). En modo **Audio** lanza `mpv` con `--no-video --force-window=no`.
- **Historial persistente**: en `%LOCALAPPDATA%\tubo\history.json` (búsquedas recientes como pills clickeables y videos vistos recientemente en la pantalla inicial).
- **Reproducción y barra IPC en vivo**:
  - Cambio instantáneo de video vía IPC `loadfile` (sin matar/relanzar `mpv` cuando el modo video/audio no cambió).
  - Polling IPC bidireccional en segundo plano: barra de progreso **clickeable para seek**, tiempo actual / duración (o `EN VIVO`), estado **Pausa / Reanudar**, `-10s`, `+10s`, `Vol -`, **Mute / % de volumen**, `Vol +`, `Pantalla` (fullscreen) y `Cerrar`.
  - Liveness nativo (`OpenProcess` + `WaitForSingleObject(0)`, ~5 µs; sin spawnear `tasklist.exe` ni `taskkill.exe`). Reintento automático temprano ante 403 pasajeros.

## Requisitos

- Windows 10/11 x64.
- [mpv](https://mpv.io) en `bin\mpv\mpv.exe` (o variable `TUBO_MPV`, o en `PATH`).
- Opcional: [yt-dlp](https://github.com/yt-dlp/yt-dlp) en `PATH` (o `TUBO_YTDLP`) para reproducción en `mpv` y fallback de búsqueda.
- Opcional: `ffmpeg` en `PATH` (o `TUBO_FFMPEG`) para 1080p/1440p; sin él usa 720p muxed.

## Estructura

| Ruta | Qué es |
| --- | --- |
| `pkg/tubo/core.blood` | Modelos y lógica pura: `Video`, parser InnerTube + yt-dlp, `extract_video_id`, `clean_title` O(N), `Quality`, `History`, `format_time`, `json_escape`. |
| `pkg/tubo/core_tests.blood` | 14 tests unitarios puros (corren en WSL). |
| `pkg/tubo/win_tubo.c` / `win.blood` | Capa nativa Windows: WinHTTP InnerTube async + fallback yt-dlp, pool de 4 workers de miniaturas + prune, IPC bidireccional + poller de estado, `proc_alive`/`proc_kill`, portapapeles. |
| `pkg/tubo/yt.blood` | Resolución de herramientas, historial JSON, comandos IPC, `switch_video`, `play`/`stop`. |
| `pkg/tubo/thumbs.blood` | Decodificar y reescalar miniaturas con `pkg/image`. |
| `pkg/app/main.blood` | UI nativa (`pkg/ui`), ventana redimensionable, barra en vivo, pantalla inicial con historial. |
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
- Tests: **14/14 PASS** (antes 8/8).
