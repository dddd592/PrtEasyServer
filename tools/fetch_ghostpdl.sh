#!/usr/bin/env bash
# Downloads the optional GhostPDL/Ghostscript engines used to rasterise
# PCL5/PCL-XL/PostScript jobs (see src/pdl_renderer.cpp).
#
# Layout created under third_party/ghostpdl/:
#   ghostpcl-<ver>-win64/gpcl6win64.exe   (PCL5 / PCL-XL interpreter)
#   gs/bin/gswin64c.exe                   (PostScript / PDF interpreter)
#
# Both tools are AGPLv3 (Artifex releases). Internal use is fine; redistributing
# the server with these binaries requires honouring the AGPL.
set -e
cd "$(dirname "$0")/.."

VERSION=10.08.0
BASE_URL=https://github.com/ArtifexSoftware/ghostpdl-downloads/releases/download/gs${VERSION//./}

mkdir -p third_party/ghostpdl

echo "Downloading GhostPCL ${VERSION} (win64)..."
curl -L -o /tmp/ghostpcl.zip "${BASE_URL}/ghostpcl-${VERSION}-win64.zip"
(cd third_party/ghostpdl && unzip -o -q /tmp/ghostpcl.zip)

echo "Downloading and silently installing Ghostscript ${VERSION} (win64)..."
curl -L -o /tmp/gssetup.exe "${BASE_URL}/gs${VERSION//./}w64.exe"
cmd //c "$(cygpath -w /tmp/gssetup.exe) /S /D=$(pwd -W)/third_party/ghostpdl/gs"

echo "Done. Verify with:"
ls third_party/ghostpdl/ghostpcl-${VERSION}-win64/gpcl6win64.exe
ls third_party/ghostpdl/gs/bin/gswin64c.exe
