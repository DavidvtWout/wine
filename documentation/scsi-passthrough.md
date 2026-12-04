# Configuring raw SCSI tape devices

Wine can expose explicitly selected Unix SCSI generic devices as Windows tape
device interfaces. No devices are exposed by default.

Configuration is stored in the Wine prefix at:

```
HKEY_LOCAL_MACHINE\Software\Wine\Scsi\TapeDevices
```

Each `REG_SZ` value describes one tape interface. The value name is its stable
Wine device ID and the data is an absolute Unix device path. IDs may contain
ASCII letters, digits, `_`, `-`, and `.`. Prefer persistent udev paths rather
than `/dev/sgN`, whose number can change across boots.

For example:

```sh
export WINEPREFIX=/absolute/path/to/op175-drive-0
wine reg add 'HKLM\Software\Wine\Scsi\TapeDevices' \
    /v port0 /t REG_SZ /d /dev/tape/by-id/scsi-example-port0 /f
wineboot -u
```

The synthetic SCSI adapter reports `wine_scsi` as its service name. Software
which filters adapters by service must include that name in its configuration.

Use a separate prefix for each independently configured application instance.
The registry and device discovery state are isolated per prefix. This is a
discovery policy. Unix permissions still determine which device files processes
running as the user can access, and raw SCSI commands can alter media or device
state.
