#!/bin/bash
# Builds lepton14_dcl/second-screen.jar and second-screen-system.apk. Needs a JDK, aapt, apksigner, zipalign, Debian's
# dalvik-exchange (dx), libandroid-23-java and android-framework-res.
set -euo pipefail
cd "$(dirname "$0")"
android="${ANDROID_JAR:-/usr/lib/android-sdk/platforms/android-23/android.jar}"
resources="${ANDROID_RES:-/usr/share/android-framework-res/framework-res.apk}"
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

# The part that runs in Android's system server is an app of its own.
mkdir -p "${out}/system/dcl/secondscreen"
cp "${out}"/classes/dcl/secondscreen/{BuiltIn,Properties}*.class "${out}/system/dcl/secondscreen"
dalvik-exchange --dex --min-sdk-version=26 --output="${out}/classes.dex" "${out}/system"
touch -d @0 "${out}/classes.dex"
aapt package -M system-app/AndroidManifest.xml -I "${resources}" -F "${out}/system.apk"
(cd "${out}" && TZ=UTC zip -qX9 system.apk classes.dex)
zipalign -p 4 "${out}/system.apk" "${out}/aligned.apk"
apksigner sign --key system-app/platform.pk8 --cert system-app/platform.x509.pem --v3-signing-enabled false \
    --v4-signing-enabled false --out "${out}/signed.apk" "${out}/aligned.apk"
install -m 0644 "${out}/signed.apk" ../lepton14_dcl/second-screen-system.apk
