#!/bin/bash
# ===========================================================================
#  SeldonH - make_deb.sh   (paquet Debian standard, Qt 6 de la distribution)
#  Compile llama.cpp (si besoin), SeldonH et seldonh-mcp (Release) avec le Qt du système (qmake6),
#  puis construit un vrai paquet .deb (dpkg -i / apt install ./…deb) SANS modèle de langage :
#     build/deb/seldonh_<version>-<rev>~deb13_<arch>.deb
#
#  Usage :
#     bash QtInstaller_SeldonH/make_deb.sh            paquet
#     bash QtInstaller_SeldonH/make_deb.sh rebuild    force la recompilation de llama.cpp
#     DEB_REV=2 bash QtInstaller_SeldonH/make_deb.sh  révision Debian du paquet (défaut 1)
#     VULKAN=OFF bash QtInstaller_SeldonH/make_deb.sh llama.cpp sans GPU (sinon automatique si glslc manque)
#
#  Installation :   sudo apt install ./build/deb/seldonh_1.0.0-1~deb13_amd64.deb
#  Désinstallation : sudo apt remove seldonh
#
#  Contenu :
#     /opt/seldonh/SeldonH, /opt/seldonh/seldonh-mcp, /opt/seldonh/lib/ (llama.cpp + backends CPU/Vulkan)
#     /usr/bin/seldonh, /usr/bin/seldonh-mcp (lanceurs)
#     /usr/share/applications/seldonh.desktop, icônes, /usr/share/doc/seldonh/
#  Qt, QtKeychain (qtkeychain-qt6-dev -> libqt6keychain1), libgomp, libvulkan : paquets de la distribution,
#  dépendances calculées par dpkg-shlibdeps.
#
#  Paquets pour compiler :
#     sudo apt install build-essential cmake git dpkg-dev patchelf pkg-config \
#                      qt6-base-dev qt6-base-private-dev qt6-declarative-dev qt6-svg-dev qt6-tools-dev-tools \
#                      qtkeychain-qt6-dev libvulkan-dev glslc spirv-headers
#  Un paquet par version de Debian : seldonh_<version>-<rev>~deb13_amd64.deb (trixie), ~forky (testing)…
#  Il dépend de qt6-base-private-abi (= version de Qt) : apt refuse de l'installer sur un autre Qt, il faut alors
#  relancer ce script sur la Debian visée (machine, VM ou conteneur).
#
#  Project ChronoModel Team - https://chronomodel.com/
#  author email: philippe.dufresne@univ-rennes.fr
# ===========================================================================
set -euo pipefail

# ---------------------------- A VERIFIER ---------------------------------
QMAKE=${QMAKE:-qmake6}
DEB_REV=${DEB_REV:-1}
MAINTAINER="Philippe Dufresne <philippe.dufresne@univ-rennes.fr>"
PREFIX_INST=/opt/seldonh
# -------------------------------------------------------------------------

REBUILD=0
for a in "$@"; do
    case "$a" in rebuild) REBUILD=1 ;; esac
done

INST="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$INST/.." && pwd)"
BUILD_DIR="$ROOT/build/deb-Release"
MCP_BUILD_DIR="$ROOT/build/deb-Release-mcp"
OUT_DIR="$ROOT/build/deb"
LLAMA="$ROOT/third_party/llama-install"
KEYCHAIN="$ROOT/third_party/qtkeychain-install"
NPROC=$(nproc)

VERSION=$(sed -n -E 's/^VERSION[[:space:]]*=[[:space:]]*([0-9.]+).*/\1/p' "$ROOT/SeldonH.pro" | head -n 1)
[ -n "$VERSION" ] || { echo "❌ VERSION introuvable dans SeldonH.pro"; exit 1; }
ARCH=$(dpkg --print-architecture)
PKGNAME=seldonh
# Un paquet par version de Debian (Qt et glibc de la distribution) : suffixe ~deb13 (stable) ou ~forky (testing/sid)
# (lu dans un sous-shell : /etc/os-release définit aussi VERSION, qui écraserait celle de SeldonH)
DIST_TAG=$( . /etc/os-release
            if [ -n "${VERSION_ID:-}" ]; then echo "deb${VERSION_ID%%.*}"; else echo "${VERSION_CODENAME:-sid}"; fi )
PRETTY_NAME=$( . /etc/os-release; echo "${PRETTY_NAME:-Debian}" )
DEB_VERSION="${VERSION}-${DEB_REV}~${DIST_TAG}"
DEB="$OUT_DIR/${PKGNAME}_${DEB_VERSION}_${ARCH}.deb"
STAGE="$OUT_DIR/${PKGNAME}_${DEB_VERSION}_${ARCH}"
APPDIR="$STAGE$PREFIX_INST"

echo "➡️  1 - Vérifications (SeldonH $DEB_VERSION, $ARCH, ${PRETTY_NAME:-Debian})"
command -v "$QMAKE" >/dev/null       || { echo "❌ $QMAKE introuvable (sudo apt install qt6-base-dev)"; exit 1; }
command -v dpkg-shlibdeps >/dev/null || { echo "❌ dpkg-shlibdeps introuvable (sudo apt install dpkg-dev)"; exit 1; }
command -v patchelf >/dev/null       || { echo "❌ patchelf introuvable (sudo apt install patchelf)"; exit 1; }
QT_VERSION=$("$QMAKE" -query QT_VERSION)
echo "   Qt $QT_VERSION ($("$QMAKE" -query QT_INSTALL_PREFIX))"
case "$QT_VERSION" in 6.*) ;; *) echo "❌ Qt 6 attendu, trouvé $QT_VERSION"; exit 1 ;; esac
if [ -d "$KEYCHAIN" ]; then
    echo "⚠️  $KEYCHAIN existe : qtkeychain.pri le préfère au paquet qtkeychain-qt6-dev ; il sera embarqué dans lib/."
fi

echo "➡️  2 - llama.cpp (backends dynamiques CPU + Vulkan)"
if [ "$REBUILD" = 1 ] || [ ! -e "$LLAMA/lib/libllama.so" ]; then
    if [ -z "${VULKAN:-}" ]; then
        if command -v glslc >/dev/null && pkg-config --exists vulkan 2>/dev/null; then VULKAN=ON; else VULKAN=OFF
            echo "   glslc ou libvulkan-dev absent : llama.cpp sans GPU (VULKAN=OFF)"; fi
    fi
    VULKAN="$VULKAN" bash "$ROOT/scripts/build_llama.sh"
else
    cat "$LLAMA/BUILD_INFO.txt"
fi

echo "➡️  3 - Compilation de SeldonH (Release) dans $BUILD_DIR"
mkdir -p "$BUILD_DIR"
rm -f "$BUILD_DIR/SeldonH"
( cd "$BUILD_DIR" && "$QMAKE" "$ROOT/SeldonH.pro" -spec linux-g++ "CONFIG+=release" "CONFIG-=debug" && make -j"$NPROC" )
[ -x "$BUILD_DIR/SeldonH" ] || { echo "❌ exécutable introuvable : $BUILD_DIR/SeldonH"; exit 1; }

echo "➡️  3b - Compilation de seldonh-mcp (Release) dans $MCP_BUILD_DIR"
mkdir -p "$MCP_BUILD_DIR"
rm -f "$MCP_BUILD_DIR/seldonh-mcp"
( cd "$MCP_BUILD_DIR" && "$QMAKE" "$ROOT/mcp/seldonh-mcp.pro" -spec linux-g++ "CONFIG+=release" "CONFIG-=debug" && make -j"$NPROC" )
[ -x "$MCP_BUILD_DIR/seldonh-mcp" ] || { echo "❌ seldonh-mcp introuvable"; exit 1; }

echo "➡️  4 - Arborescence du paquet dans $STAGE"
rm -rf "$STAGE"
mkdir -p "$APPDIR/lib" "$STAGE/DEBIAN" "$STAGE/usr/bin" "$STAGE/usr/share/applications" \
         "$STAGE/usr/share/icons/hicolor/256x256/apps" "$STAGE/usr/share/doc/$PKGNAME"
install -m 755 "$BUILD_DIR/SeldonH" "$APPDIR/SeldonH"
install -m 755 "$MCP_BUILD_DIR/seldonh-mcp" "$APPDIR/seldonh-mcp"
# llama.cpp : libllama, libggml, libggml-base (+ liens symboliques) et backends libggml-cpu-*.so, libggml-vulkan.so
cp -a "$LLAMA"/lib/*.so* "$APPDIR/lib/"
ls "$APPDIR/lib" | grep -E '^libggml-(cpu|vulkan)' | sed 's/^/   backend : /'
if [ -d "$KEYCHAIN/lib" ]; then cp -a "$KEYCHAIN"/lib/libqt6keychain.so* "$APPDIR/lib/"; fi

# rpath : $ORIGIN/lib pour les exécutables, $ORIGIN pour les bibliothèques (remplace les chemins de développement)
patchelf --set-rpath '$ORIGIN/lib' "$APPDIR/SeldonH"
patchelf --set-rpath '$ORIGIN/lib' "$APPDIR/seldonh-mcp"
find "$APPDIR/lib" -name '*.so*' -type f -exec patchelf --set-rpath '$ORIGIN' {} \;
strip --strip-unneeded "$APPDIR/SeldonH" "$APPDIR/seldonh-mcp"
find "$APPDIR/lib" -name '*.so*' -type f -exec strip --strip-unneeded {} \;

# Serveur MCP : chemin réel dans le LISEZMOI
sed "s|{{SELDONH_MCP}}|$PREFIX_INST/seldonh-mcp|g" "$ROOT/mcp/LISEZMOI_MCP.txt" > "$APPDIR/LISEZMOI_MCP.txt"

# Lanceurs
cat > "$STAGE/usr/bin/seldonh" <<LAUNCH
#!/bin/sh
exec $PREFIX_INST/SeldonH "\$@"
LAUNCH
cat > "$STAGE/usr/bin/seldonh-mcp" <<LAUNCH
#!/bin/sh
exec $PREFIX_INST/seldonh-mcp "\$@"
LAUNCH
chmod 755 "$STAGE/usr/bin/seldonh" "$STAGE/usr/bin/seldonh-mcp"

# Menu et icônes
install -m 644 "$ROOT/resources/icons/seldonh_256.png" "$STAGE/usr/share/icons/hicolor/256x256/apps/seldonh.png"
if [ -f "$ROOT/resources/icons/seldonh.svg" ]; then
    mkdir -p "$STAGE/usr/share/icons/hicolor/scalable/apps"
    install -m 644 "$ROOT/resources/icons/seldonh.svg" "$STAGE/usr/share/icons/hicolor/scalable/apps/seldonh.svg"
fi
cat > "$STAGE/usr/share/applications/seldonh.desktop" <<'DESKTOP'
[Desktop Entry]
Type=Application
Name=SeldonH
Comment=Assistant de datation pour ChronoModel
Exec=seldonh %F
Icon=seldonh
Terminal=false
Categories=Science;Education;
DESKTOP

# Documentation et licences
DOC="$STAGE/usr/share/doc/$PKGNAME"
{
    echo "SeldonH $VERSION - GPL-3.0-or-later (texte complet : /usr/share/common-licenses/GPL-3)"
    echo; cat "$ROOT/LICENSE"
    echo; echo "------------------------------------------------------------------"
    echo "llama.cpp (embarqué dans $PREFIX_INST/lib) - licence MIT"; echo
    cat "$ROOT/third_party/llama.cpp/LICENSE"
} > "$DOC/copyright"
cp "$ROOT/mcp/LISEZMOI_MCP.txt" "$DOC/"
sed -i "s|{{SELDONH_MCP}}|$PREFIX_INST/seldonh-mcp|g" "$DOC/LISEZMOI_MCP.txt"
printf '%s (%s) unstable; urgency=medium\n\n  * Paquet construit par make_deb.sh.\n\n -- %s  %s\n' \
    "$PKGNAME" "$DEB_VERSION" "$MAINTAINER" "$(date -R)" | gzip -9n > "$DOC/changelog.Debian.gz"
find "$STAGE" -type d -exec chmod 755 {} \;
chmod 644 "$DOC"/*

echo "➡️  5 - Dépendances (dpkg-shlibdeps)"
SHLIB_TMP=$(mktemp -d)
trap 'rm -rf "$SHLIB_TMP"' EXIT
mkdir -p "$SHLIB_TMP/debian"
printf 'Source: %s\n\nPackage: %s\nArchitecture: any\n' "$PKGNAME" "$PKGNAME" > "$SHLIB_TMP/debian/control"
mapfile -t ELFS < <(find "$APPDIR" -type f \( -name 'SeldonH' -o -name 'seldonh-mcp' -o -name '*.so*' \))
DEPENDS=$(cd "$SHLIB_TMP" && dpkg-shlibdeps -O --ignore-missing-info -l"$APPDIR/lib" "${ELFS[@]}" \
          | sed -n 's/^shlibs:Depends=//p')
[ -n "$DEPENDS" ] || { echo "❌ dpkg-shlibdeps n'a rien renvoyé"; exit 1; }
# Plugins chargés à l'exécution (pas visibles par dpkg-shlibdeps) : plateforme xcb, SVG (images et icônes)
DEPENDS="$DEPENDS, qt6-qpa-plugins, qt6-svg-plugins"
# QT += gui-private : API privée de Qt, valable pour CETTE version de Qt seulement. Fourni par libqt6core6 de Debian,
# ce paquet virtuel fait refuser l'installation par apt si le Qt du système a changé (reconstruire le paquet).
DEPENDS="$DEPENDS, qt6-base-private-abi (= $QT_VERSION)"
echo "   Depends: $DEPENDS"

INSTALLED_SIZE=$(du -sk --exclude=DEBIAN "$STAGE" | cut -f1)
cat > "$STAGE/DEBIAN/control" <<CONTROL
Package: $PKGNAME
Version: $DEB_VERSION
Architecture: $ARCH
Maintainer: $MAINTAINER
Installed-Size: $INSTALLED_SIZE
Depends: $DEPENDS
Recommends: libsecret-1-0, qt6-wayland, qt6-translations-l10n
Suggests: chronomodel
Section: science
Priority: optional
Homepage: https://chronomodel.com/
Description: assistant de datation pour archéologues et géologues (ChronoModel)
 SeldonH dialogue avec un modèle de langage local (llama.cpp, fichier .gguf
 choisi par l'utilisateur) ou distant (API compatible OpenAI) pour faire des
 datations simples, calculer des événements au sens de ChronoModel, créer des
 fichiers .chr et aider à interpréter les résultats.
 .
 Ce paquet ne contient pas de modèle de langage. Il fournit aussi le serveur
 MCP seldonh-mcp (outils de calcul pour d'autres assistants).
CONTROL

echo "➡️  6 - dpkg-deb"
dpkg-deb --root-owner-group --build "$STAGE" "$DEB"
dpkg-deb --info "$DEB" | sed -n '/Package:/,/Description:/p'

echo "➡️  7 - Vérification : bibliothèques manquantes"
if ldd "$APPDIR/SeldonH" | grep -q "not found"; then
    echo "⚠️  dépendances non trouvées :"; ldd "$APPDIR/SeldonH" | grep "not found"
else
    echo "   aucune"
fi

echo "✅ Terminé : $DEB  ($(du -h "$DEB" | cut -f1))"
echo "   Installation : sudo apt install $DEB"
