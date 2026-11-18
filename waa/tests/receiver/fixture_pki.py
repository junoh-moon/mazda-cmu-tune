"""Create identities for one loopback run. All three XML credentials are replaced."""
from datetime import datetime, timedelta, timezone
from pathlib import Path
import xml.etree.ElementTree as ET

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.x509.oid import ExtendedKeyUsageOID, NameOID


def create_pki(work: Path, stock_xml: Path):
    now = datetime.now(timezone.utc)
    ca_key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    ca_name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "Loopback test CA")])

    def certificate(subject, public_key, days):
        return (x509.CertificateBuilder().subject_name(subject).issuer_name(ca_name)
                .public_key(public_key).serial_number(x509.random_serial_number())
                .not_valid_before(now - timedelta(minutes=5))
                .not_valid_after(now + timedelta(days=days)))

    ca = (certificate(ca_name, ca_key.public_key(), 7)
          .add_extension(x509.BasicConstraints(ca=True, path_length=0), critical=True)
          .sign(ca_key, hashes.SHA256()))
    pem = serialization.Encoding.PEM
    (work / "ca.pem").write_bytes(ca.public_bytes(pem))
    for name, organization, purpose in (
            ("receiver", "Receiver fixture", ExtendedKeyUsageOID.CLIENT_AUTH),
            ("phone", "CarService", ExtendedKeyUsageOID.SERVER_AUTH)):
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        subject = x509.Name([x509.NameAttribute(NameOID.ORGANIZATION_NAME, organization),
                             x509.NameAttribute(NameOID.COMMON_NAME, name + ".localhost")])
        cert = (certificate(subject, key.public_key(), 1 if name == "phone" else 7)
                .add_extension(x509.BasicConstraints(ca=False, path_length=None), critical=True)
                .add_extension(x509.ExtendedKeyUsage([purpose]), critical=False)
                .sign(ca_key, hashes.SHA256()))
        (work / (name + ".pem")).write_bytes(cert.public_bytes(pem))
        (work / (name + ".key")).write_bytes(key.private_bytes(
            pem, serialization.PrivateFormat.TraditionalOpenSSL, serialization.NoEncryption()))
    xml = ET.parse(stock_xml)
    for tag, name in [("root_cert_file", "ca.pem"), ("client_cert_file", "receiver.pem"),
                      ("private_key_file", "receiver.key")]:
        xml.find("./head_unit/" + tag).text = "/tmp/" + name
    xml.write(work / "fixture.xml")
