test_firmware_signing_key.pem — TEST ONLY. Used by unit tests of tools/sign_firmware.py
and the device-side verifier. Devices trust only the company key (CompanyKey.hpp), so
an image signed with this key is rejected by real firmware. The production signing key
is never committed; sign_firmware.py reads it from --key / FW_SIGNING_KEY_HEX /
FW_SIGNING_KEY_FILE.
