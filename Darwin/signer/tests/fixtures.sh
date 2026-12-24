#!/bin/sh
# Makes the certificates and Mach-O files that signer_test uses.
set -eu
rm -rf "$1"
mkdir -p "$1/cache"
cd "$1"

issue() { # name, subject of the issuer
    openssl req -x509 -newkey rsa:2048 -nodes -keyout "$1-ca.key" -out "$1-ca.pem" -days 30 -subj "$2" 2>/dev/null
    openssl req -newkey rsa:2048 -nodes -keyout "$1.key" -out "$1.csr" \
        -subj "/UID=TEST/CN=Apple Development: Test/OU=ABCDE12345/O=Test/C=US" 2>/dev/null
    printf 'keyUsage=critical,digitalSignature\nextendedKeyUsage=critical,codeSigning\n' >extensions
    openssl x509 -req -in "$1.csr" -CA "$1-ca.pem" -CAkey "$1-ca.key" -CAcreateserial -days 30 -extfile extensions \
        -out "$1.pem" 2>/dev/null
}
issue test "/CN=Test CA/O=Test"
openssl pkcs12 -export -inkey test.key -in test.pem -certfile test-ca.pem -passout pass:secret -out test.p12
openssl pkcs12 -export -inkey test.key -in test.pem -passout pass:secret -out incomplete.p12
for generation in G3 G6; do
    issue "$generation" "/CN=Apple Worldwide Developer Relations Certification Authority/OU=$generation/O=Apple Inc./C=US"
    openssl pkcs12 -export -inkey "$generation.key" -in "$generation.pem" -passout pass:secret -out "$generation.p12"
done

cat >info.plist <<'PLIST'
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>test</string></dict></plist>
PLIST
echo 'int main(void) { return 42; }' >main.c
cc="xcrun --sdk macosx clang -mmacosx-version-min=14.0"
$cc -arch arm64 main.c -Wl,-sectcreate,__TEXT,__info_plist,info.plist -o thin
$cc -arch x86_64 main.c -o x86_64
lipo -create x86_64 thin -output universal
$cc -arch arm64e main.c -o arm64e
$cc -arch arm64 main.c -Wl,-no_adhoc_codesign -o unsigned
$cc -arch arm64 -dynamiclib -x c - -o library.dylib <<'C'
int answer(void) { return 42; }
C
openssl rand 67108864 >payload
$cc -arch arm64 main.c -Wl,-sectcreate,__DATA,__payload,payload -o large
