#!/usr/bin/env python3
"""Validate a device-specific package and generate its separate NVS image.

Run with the ESP-IDF Python environment. Private material never enters the app
binary. The output directory and all generated artifacts are owner-only.
"""
import argparse
import csv
import datetime as dt
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import uuid

from cryptography import x509
from cryptography.hazmat.primitives import serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID, ExtendedKeyUsageOID


def require(condition, message="Identity package validation failed"):
    if not condition:
        raise ValueError(message)


def load_package(directory, hardware_version="", public_key=None):
    directory = Path(directory).resolve()
    device = json.loads((directory / "device.json").read_text())
    for field in ("device_id", "credential_id"):
        require(str(uuid.UUID(device[field])) == device[field], f"Invalid {field}")
    credential = device["credential_id"]
    require(device["schema_version"] == 1, "Identity package validation failed")
    require(device["model"] == "ESP32-S3", "Wrong chip model")
    require(re.fullmatch(r"(?:[0-9A-F]{2}:){5}[0-9A-F]{2}", device["mac"]), "MAC must be uppercase")
    require(device["mqtt"] == {
        "host": "mqtt.ryzobee.com", "port": 8883, "client_id": credential,
        "topic_prefix": f"ryzobee/v1/devices/{credential}",
    }, "Unexpected MQTT configuration")
    if hardware_version:
        require(re.fullmatch(r"[A-Za-z0-9][A-Za-z0-9._-]{0,79}", hardware_version), "Invalid hardware version")
    names = {"client_chain": "client-chain.crt", "private_key": "client.key",
             "mqtt_ca": "mqtt-server-ca.pem", "device_ca": "device-ca.pem"}
    bundle = {name: (directory / filename).read_text() for name, filename in names.items()}
    leaf = x509.load_pem_x509_certificate((directory / "client.crt").read_bytes())
    first = x509.load_pem_x509_certificate(bundle["client_chain"].encode())
    require(first.public_bytes(serialization.Encoding.DER) == leaf.public_bytes(serialization.Encoding.DER), "Identity package validation failed")
    key = serialization.load_pem_private_key(bundle["private_key"].encode(), password=None)
    def der(key):
        return key.public_bytes(serialization.Encoding.DER, serialization.PublicFormat.SubjectPublicKeyInfo)
    require(der(key.public_key()) == der(leaf.public_key()), "Private key does not match certificate")
    require(leaf.subject.get_attributes_for_oid(NameOID.COMMON_NAME)[0].value == credential, "CN mismatch")
    require(f"urn:ryzobee:credential:{credential}" in leaf.extensions.get_extension_for_class(
        x509.SubjectAlternativeName).value.get_values_for_type(x509.UniformResourceIdentifier), "SAN mismatch")
    require(not leaf.extensions.get_extension_for_class(x509.BasicConstraints).value.ca, "Identity package validation failed")
    require(ExtendedKeyUsageOID.CLIENT_AUTH in leaf.extensions.get_extension_for_class(x509.ExtendedKeyUsage).value, "Identity package validation failed")
    require(leaf.extensions.get_extension_for_class(x509.KeyUsage).value.digital_signature, "Identity package validation failed")
    now = dt.datetime.now(dt.timezone.utc)
    require(leaf.not_valid_before_utc <= now < leaf.not_valid_after_utc, "Certificate is not currently valid")
    subprocess.run(["openssl", "verify", "-purpose", "sslclient", "-CAfile", str(directory / "device-ca.pem"),
                    "-untrusted", str(directory / "client-chain.crt"), str(directory / "client.crt")],
                   check=True, capture_output=True)
    x509.load_pem_x509_certificate(bundle["mqtt_ca"].encode())
    bundle.update(device=device, hardware_version=hardware_version, ota_public_key="")
    key_id = None
    if public_key:
        pem = Path(public_key).read_text()
        require("PRIVATE KEY" not in pem, "Provide only the OTA public key")
        release_key = serialization.load_pem_public_key(pem.encode())
        require(isinstance(release_key, ec.EllipticCurvePublicKey) and isinstance(release_key.curve, ec.SECP256R1), "Identity package validation failed")
        require(hardware_version, "OTA key requires the board's actual hardware version")
        bundle["ota_public_key"] = pem
        key_id = hashlib.sha256(der(release_key)).hexdigest()
    return bundle, key_id


def partition_layout(path):
    """Use the build's actual binary partition table; never guess an offset."""
    sys.path.insert(0, str(Path(os.environ["IDF_PATH"]) / "components/partition_table"))
    import gen_esp32part
    table = gen_esp32part.PartitionTable.from_binary(Path(path).read_bytes())
    partitions = {p.name: p for p in table}
    part = partitions["identity"]
    require(part.type == 1 and part.subtype == 2, "Identity must be a dedicated NVS partition")
    return part.offset, part.size


def generate(bundle, output, size):
    output = Path(output).resolve()
    output.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
    generator = Path(os.environ["IDF_PATH"]) / "components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py"
    with tempfile.TemporaryDirectory(prefix="identity-", dir=output.parent) as temp:
        temp = Path(temp)
        raw = temp / "bundle.json"
        raw.write_text(json.dumps(bundle, separators=(",", ":")))
        raw.chmod(0o600)
        spec = temp / "identity.csv"
        with spec.open("w", newline="") as f:
            writer = csv.writer(f)
            writer.writerows([["key", "type", "encoding", "value"],
                              ["ryzobee", "namespace", "", ""], ["bundle", "file", "binary", str(raw)]])
        subprocess.run([sys.executable, str(generator), "generate", str(spec), str(output), hex(size)], check=True)
    output.chmod(0o600)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--certificate", default="certificate")
    parser.add_argument("--hardware-version", default="")
    parser.add_argument("--ota-public-key")
    parser.add_argument("--partition-table", default="build/partition_table/partition-table.bin")
    parser.add_argument("--output", default="build/private/ryzobee-identity.bin")
    parser.add_argument("--flash", action="store_true", help="Write the separate identity partition after verifying hardware MAC")
    parser.add_argument("--port", default="/dev/ttyACM0")
    args = parser.parse_args()
    os.umask(0o077)
    bundle, key_id = load_package(args.certificate, args.hardware_version, args.ota_public_key)
    offset, size = partition_layout(args.partition_table)
    generate(bundle, args.output, size)
    print(f"Validated identity: device={bundle['device']['device_id']} MAC={bundle['device']['mac']}")
    print(f"OTA key: {key_id or 'not installed; real upgrades will be rejected'}")
    print(f"Identity partition: offset={offset:#x}, size={size:#x}")
    if args.flash:
        probe = subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", args.port, "read_mac"],
                               check=True, capture_output=True, text=True)
        matches = re.findall(r"MAC:\s*([0-9a-f:]{17})", probe.stdout, re.I)
        require(matches and matches[-1].upper() == bundle["device"]["mac"], "Hardware MAC mismatch; nothing written")
        # Match against the table actually installed on the target, before any write.
        with tempfile.TemporaryDirectory(prefix="ryzobee-layout-") as temp:
            installed = Path(temp) / "partition-table.bin"
            subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", args.port,
                            "read_flash", "0x8000", "0x1000", str(installed)], check=True, capture_output=True)
            require(partition_layout(installed) == (offset, size), "Installed identity partition does not match the build")
        subprocess.run([sys.executable, "-m", "esptool", "--chip", "esp32s3", "--port", args.port,
                        "--baud", "460800", "write_flash", hex(offset), args.output], check=True)


if __name__ == "__main__":
    main()
