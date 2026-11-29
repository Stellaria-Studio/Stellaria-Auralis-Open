#!/usr/bin/env bash
# Product client only: BasicX owns all model loading and device execution.
set -euo pipefail
client_root="${HOME}/.basicx/client-env"
python3 -m venv "$client_root"
"$client_root/bin/python3" -m pip install numpy soundfile
printf 'Auralis client ready: %s/bin/python3\n' "$client_root"
printf 'Start basicxd and its HTTP facade, or configure BASICX_HTTP_URL and BASICX_SERVICE_TOKEN.\n'
