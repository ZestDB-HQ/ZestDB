"""Connect over TLS and check the server's certificate: without `cert`, the traffic is encrypted but anyone could pretend
to be the server."""
import os
import sys

import zestdb

cert = sys.argv[1] if len(sys.argv) > 1 else "certs/cert.pem"
port = int(os.environ.get("ZEST_PORT", "7321"))

with zestdb.connect("localhost", port=port, username="demo", password="demo", tls=True, cert=cert) as client:
    client.set("hello", "over TLS")
    print(client.get("hello"))
