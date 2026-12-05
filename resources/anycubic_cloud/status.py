"""Read Kobra S1 Max status for the native Device panel."""

import asyncio
import json
import os
from pathlib import Path


class SetupError(Exception):
    pass


CREDENTIAL_FIELDS = (
    "app_id", "app_secret", "client_id_web", "client_id_app",
    "mqtt_ca_pem", "mqtt_client_cert_pem", "mqtt_client_key_pem",
)


def read_configuration():
    filename = os.environ.get("SCHNITTSLICER_ANYCUBIC_CONFIG")
    if not filename:
        raise SetupError
    try:
        with Path(filename).open(encoding="utf-8") as stream:
            config = json.load(stream)
        fields = ("token", *CREDENTIAL_FIELDS)
        if not all(isinstance(config[field], str) and config[field].strip() for field in fields):
            raise SetupError
        return config
    except (OSError, ValueError, KeyError, TypeError) as error:
        raise SetupError from error


async def read_status(config):
    import aiohttp
    from anycubic_cloud_client import (
        AnycubicCloudClient,
        AuthMode,
        CloudSecrets,
        CredentialsRejectedError,
        Region,
        SecretsInvalidError,
    )

    try:
        secrets = CloudSecrets(**{field: config[field] for field in CREDENTIAL_FIELDS})
    except SecretsInvalidError as error:
        raise SetupError from error

    try:
        async with aiohttp.ClientSession(timeout=aiohttp.ClientTimeout(total=12)) as session:
            cloud = AnycubicCloudClient.from_entry(
                session, secrets, token=config["token"],
                auth_mode=AuthMode.SLICER, region=Region.INTERNATIONAL,
            )
            await cloud.check()
            printers = await cloud.get_printers()
            matches = [
                printer for printer in printers
                if printer.id and (
                    printer.machine_type == 20029 or
                    (printer.model or "").strip().casefold() in {"anycubic kobra s1 max", "kobra s1 max"}
                )
            ]
            if not matches:
                return {"status": "missing_printer"}
            details = await asyncio.gather(*(cloud.get_printer(printer.id) for printer in matches))
            return {
                "status": "ok",
                "printers": [
                    {
                        "name": detail.name or summary.name or "Anycubic Kobra S1 Max",
                        "nozzle": detail.nozzle_temp,
                        "bed": detail.hotbed_temp,
                    }
                    for summary, detail in zip(matches, details, strict=True)
                ],
            }
    except CredentialsRejectedError:
        return {"status": "credentials_rejected"}


def main():
    try:
        result = asyncio.run(asyncio.wait_for(read_status(read_configuration()), timeout=30))
    except SetupError:
        result = {"status": "configuration_required"}
    except ImportError:
        result = {"status": "dependency_missing"}
    except Exception:
        # Exceptions from the HTTP client can include account data or request headers.
        result = {"status": "unavailable"}
    print(json.dumps(result, ensure_ascii=True))


if __name__ == "__main__":
    main()
