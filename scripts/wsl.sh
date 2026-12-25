#!/bin/sh
# check/test de Tubo en WSL. Los paquetes pkg/ se montan desde un filesystem
# Linux, asi que el proyecto se copia a ~/tubo (excluyendo bin/ y build/).
#
#   wsl -d archlinux -- sh /mnt/g/Proyectos/_herramientas/tubo/scripts/wsl.sh test
set -eu
export PATH="$HOME/.blood/bin:$PATH"
SRC=/mnt/g/Proyectos/_herramientas/tubo
WORK="$HOME/tubo"
mkdir -p "$WORK"
find "$WORK" -mindepth 1 -maxdepth 1 ! -name .blood -exec rm -rf {} +
(cd "$SRC" && tar cf - --exclude=.blood --exclude=bin --exclude=build .) | (cd "$WORK" && tar xf -)
cd "$WORK"
cmd="${1:-all}"
[ $# -gt 0 ] && shift || true
case "$cmd" in
    test)
        blood pkg lock >/dev/null
        blood pkg fetch >/dev/null
        if [ $# -eq 0 ]; then
            set -- pkg/tubo
        fi
        blood test "$@"
        ;;
    check) blood check "$@" ;;
    lint) blood lint "$@" ;;
    build)
        mkdir -p "$HOME/tubo-bin"
        blood build tubo.app.main -o "$HOME/tubo-bin/tubo"
        echo "built $HOME/tubo-bin/tubo"
        ;;
    all)
        blood pkg lock >/dev/null
        blood pkg fetch >/dev/null
        blood test pkg/tubo
        ;;
    *)
        echo "usage: wsl.sh [test|check|lint|build|all]" >&2
        exit 2
        ;;
esac
