#! /bin/bash
# Downloads version of Emscripten SDK required for this version of AVS.
# Sets environment variables needed for this version of AVS, run using source:
#
# source scripts/wasm_devenv.sh
#
# This will place the SDKs in $WORKSPACE/devtools
#

if [ "$WORKSPACE" = "" ]; then
	AVS_DEVTOOLS_ROOT=devtools
else
	AVS_DEVTOOLS_ROOT=$WORKSPACE/devtools
fi

PLATFORM=$(uname -s | awk '{ print tolower($1) }')
MACHINE=$(uname -m)

EMSDK_VER=3.1.21

if [ ! -e $AVS_DEVTOOLS_ROOT ]; then
	mkdir -p $AVS_DEVTOOLS_ROOT
fi

pushd $AVS_DEVTOOLS_ROOT > /dev/null

if [ ! -e emsdk ]; then
	git clone https://github.com/emscripten-core/emsdk.git
fi

cd emsdk

EMSDK_MANAGER_COMMIT=54308666727717d0d3fbd60cded1a2fc43d98bc7

if [ "$(git rev-parse HEAD)" != "$EMSDK_MANAGER_COMMIT" ]; then
  git fetch origin "$EMSDK_MANAGER_COMMIT" || return 1
  git checkout --detach "$EMSDK_MANAGER_COMMIT" || return 1
fi

if [ ! -e emscripten/$EMSDK_VER ]; then
  echo "Installing EMSDK $EMSDK_VER"
  ./emsdk install $EMSDK_VER
fi

echo "Setting EMSDK $EMSDK_VER"
./emsdk activate $EMSDK_VER > /dev/null
echo "Setting environment variables"
. ./emsdk_env.sh

popd > /dev/null