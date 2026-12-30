`platform.pk8` and `platform.x509.pem` are the test key that Android's source publishes, from
[build/target/product/security](https://android.googlesource.com/platform/build/+/refs/heads/android14-release/target/product/security/).
They are not secret. Lepton 14 is signed with them, and only an app with the system's signature runs in its system server.
