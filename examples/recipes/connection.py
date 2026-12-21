"""How every recipe connects: to a local server, as the user of the repository's config.yaml unless told otherwise."""
import os
import warnings

import zestdb

# For a local server without TLS (see ../tls for one with it)
warnings.filterwarnings("ignore", category=zestdb.InsecureConnectionWarning)


def connect(username: str | None = None, password: str | None = None) -> zestdb.Client:
    return zestdb.connect(os.environ.get("ZEST_HOST", "127.0.0.1"), port=int(os.environ.get("ZEST_PORT", "7321")),
                          username=username or os.environ.get("ZEST_USER", "bob"),
                          password=password or os.environ.get("ZEST_PASSWORD", "bob"))
