# MQTT Root CA Certificate Placement (Git-Safe)

Place your private MQTT Root CA certificate **only locally** (never commit it to Git!).

All `*.crt`, `*.pem`, `*.cer`, `*.der`, `*.key`, `*.p12`, `*.pfx` files as well as
`certs/*` certificate files and generated `mqtt_ca_cert.h` headers are excluded via `.gitignore`.

## Option 1: Untracked file in this directory (default)

Save the PEM-encoded Root CA certificate to:

```text
firmware/esp32/gdoor/certs/mqtt-ca.crt
```

(or `firmware/esp32/gdoor/certs/mqtt-ca.pem`) with content:

```text
<PRIVATE_MQTT_ROOT_CA_PEM>
```

Verify that Git ignores the file before committing anything:

```bash
git check-ignore -v firmware/esp32/gdoor/certs/mqtt-ca.crt
```

## Option 2: External file via environment variable

Keep the certificate completely outside the repository and pass its path at build time:

```bash
GDOOR_MQTT_CA_FILE=/secure/path/to/mqtt-ca.crt pio run
```

If `GDOOR_MQTT_CA_FILE` is set and the file does not exist, the build aborts immediately.

## Strict build mode (recommended for production builds)

Require a valid CA certificate to be present during compilation:

```bash
GDOOR_REQUIRE_MQTT_CA=1 GDOOR_MQTT_CA_FILE=/secure/path/to/mqtt-ca.crt pio run
```

Without `GDOOR_REQUIRE_MQTT_CA=1` and without a CA file, the build succeeds with
`GDOOR_HAS_EMBEDDED_MQTT_CA 0` and emits a warning; TLS connections will **fail closed**
at runtime unless a valid CA is provided via LittleFS (or the debug-only
`-DGDOOR_MQTT_TLS_INSECURE` flag is explicitly enabled).

## Option 3: Runtime override via LittleFS (CA rotation without reflashing)

Upload a PEM file to LittleFS at `/mqtt_ca.pem` (max 4096 bytes). If present and valid
(contains `BEGIN CERTIFICATE` / `END CERTIFICATE`, no `PRIVATE KEY`), it takes
precedence over the build-time embedded CA certificate.

## Broker certificate requirements

For the provided `CN = Private MQTT Root CA` (`Basic Constraints: CA:TRUE, pathlen:0`):

- **Direct signing required (`pathlen:0`)**: The MQTT broker leaf certificate must be
  signed directly by this Root CA (no intermediate CA allowed).
- **SAN required (Hostname/IP verification)**: Configure a Subject Alternative Name
  (`DNS:<broker.fqdn>` or `IP:<broker-ip>`) matching the exact value entered in the
  GDoor WebPortal `MQTT Server` field.
- **No private keys**: `scripts/inject_mqtt_ca.py` and the firmware both reject any
  file containing `PRIVATE KEY`.
