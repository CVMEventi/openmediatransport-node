#!/bin/bash
# Runs inside ubuntu:22.04 (see build.sh): builds libomt and libvmx for the
# container's architecture. Building on Ubuntu 22.04 keeps the libraries
# loadable on glibc 2.34 and later. /src holds clones of libomtnet, libomt and
# libvmx at the release commits; the results go to /out/linux-<arch>.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
apt-get install -y -qq --no-install-recommends clang zlib1g-dev curl ca-certificates libicu70 binutils >/dev/null

curl -sSL https://dot.net/v1/dotnet-install.sh -o /tmp/dotnet-install.sh
bash /tmp/dotnet-install.sh --channel 8.0 --install-dir /opt/dotnet >/dev/null
export PATH=/opt/dotnet:$PATH DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1
dotnet --version

cp -r /src /build
cd /build

# Same runpath as the libraries shipped so far: libomt finds libvmx next to itself.
cat > libomt/Directory.Build.targets <<'XML'
<Project>
  <ItemGroup Condition="$(RuntimeIdentifier.StartsWith('linux'))">
    <LinkerArg Include="-Wl,-rpath,'$ORIGIN'" />
  </ItemGroup>
</Project>
XML

case "$(uname -m)" in
  x86_64) rid=linux-x64 ;;
  aarch64) rid=linux-arm64 ;;
esac

dotnet build libomtnet/libomtnet.csproj -c Release
dotnet publish libomt/libomt.csproj -r $rid -c Release

cd libvmx/build
if [ "$rid" = linux-x64 ]; then
  clang++ -O3 -std=c++17 -fdeclspec -fPIC -mlzcnt -mavx2 -mbmi -shared -Wl,-rpath,'$ORIGIN' \
    ../src/vmxcodec_x86.cpp ../src/vmxcodec_avx2.cpp ../src/vmxcodec.cpp -o libvmx.so
else
  clang++ -O3 -std=c++17 -fdeclspec -fPIC -shared -Wl,-rpath,'$ORIGIN' \
    ../src/vmxcodec_arm.cpp ../src/vmxcodec.cpp -o libvmx.so
fi

mkdir -p /out/$rid
cp /build/libomt/bin/Release/net8.0/$rid/publish/libomt.so /out/$rid/
cp /build/libvmx/build/libvmx.so /out/$rid/
cp /build/libomt/libomt.h /out/$rid/
strip --strip-unneeded /out/$rid/libvmx.so
readelf -d /out/$rid/libomt.so | grep -E "NEEDED|RUNPATH"
echo "max glibc: $(readelf -V /out/$rid/*.so | grep -o 'GLIBC_2\.[0-9]*' | sort -uV | tail -1)"
ls -la /out/$rid
