"""A device's own key, as a browser keeps it: P-256, signed with the openssl program."""
import base64, os, subprocess, tempfile


class DeviceKey:
    def __init__(self):
        self.pem = subprocess.run(["openssl", "ecparam", "-name", "prime256v1", "-genkey", "-noout"], check=True, capture_output=True).stdout
        der = subprocess.run(["openssl", "ec", "-pubout", "-outform", "DER"], input=self.pem, check=True, capture_output=True).stdout
        self.public = base64.b64encode(der[-65:]).decode()

    def sign(self, text):
        """r and s, 32 bytes each, as WebCrypto gives them."""
        handle, path = tempfile.mkstemp()
        try:
            os.write(handle, self.pem)
            os.close(handle)
            der = subprocess.run(["openssl", "dgst", "-sha256", "-sign", path], input=text.encode(), check=True, capture_output=True).stdout
        finally:
            os.unlink(path)
        numbers, at = [], 2
        for _ in range(2):
            size = der[at + 1]
            numbers.append(int.from_bytes(der[at + 2:at + 2 + size], "big").to_bytes(32, "big"))
            at += 2 + size
        return base64.b64encode(b"".join(numbers)).decode()


class Device:
    """Asks to connect, then opens sessions. `ask(path, body)` posts and returns (status, answer)."""

    def __init__(self, ask, host, **claim):
        self.ask, self.host, self.key = ask, host, DeviceKey()
        self.claimed = ask("/phone-access/claim", {"key": self.key.public, **claim})
        self.id, self.number = (self.claimed[1] or {}).get("id"), (self.claimed[1] or {}).get("number")

    def state(self):
        return self.ask("/phone-access/session", {"id": self.id})

    def proof(self, nonce, host=None):
        return {"id": self.id, "nonce": nonce, "signature": self.key.sign("nubols remote access\n%s\n%s" % (host or self.host, nonce))}

    def session(self):
        return self.ask("/phone-access/session", self.proof(self.state()[1]["nonce"]))[1]["token"]
