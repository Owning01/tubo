# Tubo

Navegador mínimo de YouTube sin Chromium, escrito en [Blood](https://bloodlang.dev) con interfaz nativa (`pkg/ui`).
Busca videos, muestra miniaturas y los reproduce en mpv. Sin WebView, sin Electron, sin navegador.

## Qué hace

- **Buscar**: campo de búsqueda + botón; Enter busca (yt-dlp, 20 resultados, títulos limpios sin emojis).
- **Lista**: miniatura, título, canal · duración · vistas ("EN VIVO" en directos), selección con ↑ ↓, rueda del mouse y scroll.
- **Miniaturas**: curl en segundo plano + `pkg/image` para decodificar y reescalar a 240×135 (caché en `%TEMP%\tubo-thumbs`).
- **Reproducir**: Enter o clic abre mpv con el video (hasta 1080p si hay ffmpeg; si no, 720p muxed).
- **Barra del reproductor** (al pie, mientras hay algo sonando): Pausa, -10s, +10s, Vol -, Vol +, Pantalla (fullscreen), Cerrar.
  Los botones hablan con mpv por su named pipe JSON IPC (`\\.\pipe\tubo-mpv-N`).
- Si mpv se cierra (fin del video o `q`), el estado se limpia solo. Si se cae al arrancar (p. ej. un 403 pasajero de YouTube), reintenta hasta 2 veces.
- Cerrar Tubo cierra el mpv que lanzó.

## Requisitos

- Windows 10/11 x64.
- [mpv](https://mpv.io) en `bin\mpv\mpv.exe` (o variable `TUBO_MPV`, o en `PATH`).
- [yt-dlp](https://github.com/yt-dlp/yt-dlp) en `PATH` (o variable `TUBO_YTDLP`).
- Opcional: `ffmpeg` en `PATH` (o `TUBO_FFMPEG`) para 1080p; sin él se usa 720p ya muxed.
- `curl` (viene con Windows) para las miniaturas.

## Uso

```
build\Tubo.exe
```

Escribí lo que quieras ver y apretá Enter. ↑ ↓ para elegir; Enter o clic para reproducir.
El video se abre en su propia ventana mpv (tiene su OSC y sus teclas: espacio pausa, ← → busca, f pantalla completa, q cierra).
Los controles de abajo (en la ventana de Tubo) también manejan ese mpv.

## Estructura

| Ruta | Qué es |
| --- | --- |
| `pkg/tubo/core.blood` | Datos y parsers puros: `Video`, argumentos de yt-dlp, parseo TSV, limpieza de títulos, formato de meta. |
| `pkg/tubo/core_tests.blood` | Tests puros del core (se corren en WSL). |
| `pkg/tubo/yt.blood` | Sistema: encontrar mpv/yt-dlp/ffmpeg/curl, buscar, bajar miniaturas, lanzar mpv, IPC (`ipc_send`, comandos) y liveness (`process_alive`). |
| `pkg/tubo/thumbs.blood` | Decodificar y reescalar miniaturas con `pkg/image`. |
| `pkg/app/main.blood` | Interfaz y estado (`pkg/ui`, patrón `ui.app.Runner`): búsqueda, lista, scroll, reproducción, barra del reproductor. |
| `pkg/app/uix.blood`, `theme.blood` | Helpers de layout absoluto y paleta. |
| `scripts/build-win.cmd` | Compila para Windows → `build\Tubo.exe` (GUI subsystem). |
| `scripts/wsl.sh` | `check`/`test` en WSL (copia el proyecto a `~/tubo`). |

## Compilar y probar

```cmd
scripts\build-win.cmd
```

```sh
wsl -d archlinux -- sh /mnt/g/Proyectos/_herramientas/tubo/scripts/wsl.sh test
```

## Notas

- Uso de RAM medido: Tubo ~105 MB de working set; mpv ~230 MB reproduciendo 1080p (con hwdec y caché limitada a 64+24 MiB).
- El mpv se lanza con `--autofit=1280x720 --hwdec=auto-safe --cache=yes --demuxer-max-bytes=64MiB --demuxer-max-back-bytes=24MiB --focus-on=all --force-window=yes`.
- El resultado de la búsqueda se escribe con `--print-to-file` a `%TEMP%\tubo-search.txt` para no pelear con la codificación de stdout en Windows.
- No se puede escribir texto con espacios y a la vez usar la barra espaciadora como atajo de pausa en la ventana de Tubo (el campo de búsqueda la consume): la pausa va por el botón o desde la ventana de mpv.
