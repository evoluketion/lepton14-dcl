#!/bin/bash
# Builds lepton14_dcl/second-screen.jar. Needs a JDK, Debian's dalvik-exchange (dx) and libandroid-23-java.
set -euo pipefail
cd "$(dirname "$0")"
android="${ANDROID_JAR:-/usr/lib/android-sdk/platforms/android-23/android.jar}"
out="$(mktemp -d)"
trap 'rm -rf "${out}"' EXIT
mkdir "${out}/stubs" "${out}/classes"
find stubs -name '*.java' -exec javac -nowarn -Xlint:-options -source 8 -target 8 -bootclasspath "${android}" \
    -d "${out}/stubs" {} +
# The stubs go first only for the compiler; Android's own classes are the ones that run.
find src -name '*.java' -exec javac -Xlint:all,-options -Werror -source 8 -target 8 \
    -bootclasspath "${android}:${out}/stubs" -d "${out}/classes" {} +
dalvik-exchange --dex --min-sdk-version=26 --output="${out}/classes.dex" "${out}/classes"
# Fixed name, order and time, so the same source always packs to the same bytes.
touch -d @0 "${out}/classes.dex"
(cd "${out}" && TZ=UTC zip -qX9 second-screen.jar classes.dex)
install -m 0644 "${out}/second-screen.jar" ../lepton14_dcl/second-screen.jar
