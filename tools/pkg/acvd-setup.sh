#!/usr/bin/env bash
# Linux: builds the ACVD native port from your own disc and PS3 system software (README-TESTER.txt).
exec bash "$(dirname "${BASH_SOURCE[0]}")/port/tools/acvd-setup.sh" "$@"
