/*
 * Wine SCSI device registration
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>
#include <stdlib.h>

#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <devguid.h>
#include <setupapi.h>
#define WINE_MOUNTMGR_EXTENSIONS
#include <ddk/mountmgr.h>

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(wineboot);

#define MAX_TAPE_DEVICES 256

static const WCHAR config_key_name[] = L"Software\\Wine\\Scsi\\TapeDevices";
static const WCHAR adapter_instance[] = L"ROOT\\WINESCSI\\0000";
static const WCHAR adapter_hardware_id[] = L"ROOT\\WINESCSI\0";
static const WCHAR tape_hardware_id[] = L"SCSI\\SEQUENTIAL&VEN_WINE&PROD_RAW\0";
static const WCHAR scsi_service[] = L"wine_scsi";
static const GUID wine_tape_interface_guid =
    {0x53f5630b, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
static const GUID wine_storageport_interface_guid = /* GUID_DEVINTERFACE_STORAGEPORT */
    {0x2accfe60, 0xc130, 0x11d2, {0xb0, 0x82, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};
static const DEVPROPKEY wine_device_parent_key =
    {{0x4340a6c5, 0x93fa, 0x4706, {0x97, 0x2c, 0x7b, 0x64, 0x80, 0x08, 0xa5, 0xa7}}, 8};

struct tape_config
{
    WCHAR *id;
    WCHAR *path;
};

static WCHAR *strdupW( const WCHAR *str )
{
    WCHAR *ret;
    SIZE_T size = (wcslen( str ) + 1) * sizeof(*str);

    if ((ret = malloc( size ))) memcpy( ret, str, size );
    return ret;
}

static BOOL valid_device_id( const WCHAR *id )
{
    const WCHAR *p;

    if (!*id) return FALSE;
    for (p = id; *p; p++)
    {
        if ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
            (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.') continue;
        return FALSE;
    }
    return TRUE;
}

static int __cdecl compare_tape_config( const void *left, const void *right )
{
    const struct tape_config *a = left, *b = right;
    return wcsicmp( a->id, b->id );
}

static void free_tape_config( struct tape_config *devices, unsigned int count )
{
    unsigned int i;

    for (i = 0; i < count; i++)
    {
        free( devices[i].id );
        free( devices[i].path );
    }
    free( devices );
}

static struct tape_config *read_tape_config( unsigned int *ret_count )
{
    DWORD count, max_name, max_data, index, name_len, data_len, type;
    struct tape_config *devices = NULL, *new_devices;
    WCHAR *name = NULL, *path = NULL;
    unsigned int device_count = 0;
    LSTATUS status;
    HKEY key;

    *ret_count = 0;

    /* @@ Wine registry key: HKLM\Software\Wine\Scsi\TapeDevices */
    if (RegOpenKeyExW( HKEY_LOCAL_MACHINE, config_key_name, 0, KEY_QUERY_VALUE, &key )) return NULL;
    if (RegQueryInfoKeyW( key, NULL, NULL, NULL, NULL, NULL, NULL, &count,
                          &max_name, &max_data, NULL, NULL )) goto done;

    if (!(name = malloc( (max_name + 1) * sizeof(*name) )) ||
        !(path = malloc( max_data + sizeof(*path) ))) goto done;

    for (index = 0; index < count; index++)
    {
        name_len = max_name + 1;
        data_len = max_data;
        status = RegEnumValueW( key, index, name, &name_len, NULL, &type, (BYTE *)path, &data_len );
        if (status)
        {
            WARN( "failed to read SCSI tape configuration value %lu, error %lu\n", index, status );
            continue;
        }
        if (type != REG_SZ || data_len < sizeof(*path) || data_len % sizeof(*path))
        {
            WARN( "ignoring SCSI tape %s with invalid registry type or size\n", debugstr_w(name) );
            continue;
        }
        path[data_len / sizeof(*path)] = 0;
        if (!valid_device_id( name ) ||
            wcslen( name ) + ARRAY_SIZE(L"SCSI\\SEQUENTIAL&VEN_WINE&PROD_RAW\\") >= MAX_DEVICE_ID_LEN)
        {
            WARN( "ignoring invalid SCSI tape id %s\n", debugstr_w(name) );
            continue;
        }
        if (path[0] != '/')
        {
            WARN( "ignoring SCSI tape %s with non-absolute Unix path %s\n",
                  debugstr_w(name), debugstr_w(path) );
            continue;
        }
        if (device_count == MAX_TAPE_DEVICES)
        {
            WARN( "ignoring SCSI tape %s; at most %u devices are supported\n", debugstr_w(name), MAX_TAPE_DEVICES );
            continue;
        }

        if (!(new_devices = realloc( devices, (device_count + 1) * sizeof(*devices) ))) goto done;
        devices = new_devices;
        devices[device_count].id = NULL;
        devices[device_count].path = NULL;
        if (!(devices[device_count].id = strdupW( name )) ||
            !(devices[device_count].path = strdupW( path )))
        {
            free( devices[device_count].id );
            free( devices[device_count].path );
            goto done;
        }
        device_count++;
    }

    qsort( devices, device_count, sizeof(*devices), compare_tape_config );
    *ret_count = device_count;

done:
    free( name );
    free( path );
    RegCloseKey( key );
    if (!*ret_count && device_count)
    {
        free_tape_config( devices, device_count );
        devices = NULL;
    }
    return devices;
}

static BOOL set_device_string_property( HDEVINFO set, SP_DEVINFO_DATA *device, DWORD property,
                                        const WCHAR *value )
{
    return SetupDiSetDeviceRegistryPropertyW( set, device, property, (const BYTE *)value,
                                               (wcslen( value ) + 1) * sizeof(*value) );
}

static BOOL create_scsi_device( HDEVINFO set, const WCHAR *instance, const GUID *class,
                                const WCHAR *description, const WCHAR *hardware_id,
                                DWORD hardware_id_size, SP_DEVINFO_DATA *device )
{
    BOOL created = TRUE;

    device->cbSize = sizeof(*device);
    if (!SetupDiCreateDeviceInfoW( set, instance, class, description, NULL, 0, device ))
    {
        created = FALSE;
        if (GetLastError() != ERROR_DEVINST_ALREADY_EXISTS ||
            !SetupDiOpenDeviceInfoW( set, instance, NULL, 0, device ))
        {
            WARN( "failed to create SCSI device %s, error %lu\n", debugstr_w(instance), GetLastError() );
            return FALSE;
        }
    }

    set_device_string_property( set, device, SPDRP_DEVICEDESC, description );
    set_device_string_property( set, device, SPDRP_SERVICE, scsi_service );
    SetupDiSetDeviceRegistryPropertyW( set, device, SPDRP_HARDWAREID,
                                       (const BYTE *)hardware_id, hardware_id_size );
    if (created && !SetupDiRegisterDeviceInfo( set, device, 0, NULL, NULL, NULL ))
    {
        WARN( "failed to register SCSI device %s, error %lu\n", debugstr_w(instance), GetLastError() );
        return FALSE;
    }
    return TRUE;
}

static WCHAR *get_interface_path( HDEVINFO set, SP_DEVICE_INTERFACE_DATA *iface )
{
    SP_DEVICE_INTERFACE_DETAIL_DATA_W *detail;
    DWORD size;

    SetupDiGetDeviceInterfaceDetailW( set, iface, NULL, 0, &size, NULL );
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER ||
        !(detail = malloc( size ))) return NULL;

    detail->cbSize = sizeof(*detail);
    if (!SetupDiGetDeviceInterfaceDetailW( set, iface, detail, size, NULL, NULL ))
    {
        free( detail );
        return NULL;
    }
    return (WCHAR *)detail;
}

static void create_device_symlink( const WCHAR *name, const WCHAR *unix_path );

static void unlink_interface( HDEVINFO set, SP_DEVINFO_DATA *device, const GUID *guid )
{
    SP_DEVICE_INTERFACE_DATA iface = {sizeof(iface)};
    WCHAR *buffer, *path;

    if (!SetupDiEnumDeviceInterfaces( set, device, guid, 0, &iface )) return;
    if (!(buffer = get_interface_path( set, &iface ))) return;
    path = ((SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buffer)->DevicePath;
    if (!wcsncmp( path, L"\\\\?\\", 4 ))
        create_device_symlink( path + 4, NULL );
    free( buffer );
}

static BOOL is_wine_tape_device( const WCHAR *instance )
{
    return !wcsnicmp( instance, L"SCSI\\SEQUENTIAL&VEN_WINE&PROD_RAW\\",
                      ARRAY_SIZE(L"SCSI\\SEQUENTIAL&VEN_WINE&PROD_RAW\\") - 1 ) ||
           !wcsnicmp( instance, L"SCSI\\SEQUENTIAL&VEN_WINE&PROD_SG\\",
                      ARRAY_SIZE(L"SCSI\\SEQUENTIAL&VEN_WINE&PROD_SG\\") - 1 );
}

static BOOL is_wine_scsi_adapter( const WCHAR *instance )
{
    return !wcsnicmp( instance, L"ROOT\\WINESCSI\\", ARRAY_SIZE(L"ROOT\\WINESCSI\\") - 1 ) ||
           !wcsnicmp( instance, L"ROOT\\WINE_SCSI\\", ARRAY_SIZE(L"ROOT\\WINE_SCSI\\") - 1 );
}

static void remove_scsi_devices(void)
{
    SP_DEVINFO_DATA device = {sizeof(device)};
    WCHAR instance[MAX_DEVICE_ID_LEN];
    HDEVINFO set;
    DWORD index;

    set = SetupDiGetClassDevsW( &wine_tape_interface_guid, NULL, NULL, DIGCF_DEVICEINTERFACE );
    if (set != INVALID_HANDLE_VALUE)
    {
        for (index = 0; SetupDiEnumDeviceInfo( set, index, &device ); index++)
        {
            if (!SetupDiGetDeviceInstanceIdW( set, &device, instance, ARRAY_SIZE(instance), NULL ) ||
                !is_wine_tape_device( instance )) continue;
            unlink_interface( set, &device, &wine_tape_interface_guid );
            SetupDiRemoveDevice( set, &device );
        }
        SetupDiDestroyDeviceInfoList( set );
    }

    /* drop the storage-port interface DOS-device mapping before the adapter node
     * itself is removed by the DIGCF_ALLCLASSES sweep below. */
    set = SetupDiGetClassDevsW( &wine_storageport_interface_guid, NULL, NULL, DIGCF_DEVICEINTERFACE );
    if (set != INVALID_HANDLE_VALUE)
    {
        for (index = 0; SetupDiEnumDeviceInfo( set, index, &device ); index++)
        {
            if (!SetupDiGetDeviceInstanceIdW( set, &device, instance, ARRAY_SIZE(instance), NULL ) ||
                !is_wine_scsi_adapter( instance )) continue;
            unlink_interface( set, &device, &wine_storageport_interface_guid );
        }
        SetupDiDestroyDeviceInfoList( set );
    }

    set = SetupDiGetClassDevsW( NULL, NULL, NULL, DIGCF_ALLCLASSES );
    if (set == INVALID_HANDLE_VALUE) return;

    for (index = 0; SetupDiEnumDeviceInfo( set, index, &device ); index++)
    {
        if (!SetupDiGetDeviceInstanceIdW( set, &device, instance, ARRAY_SIZE(instance), NULL ) ||
            (!is_wine_tape_device( instance ) && !is_wine_scsi_adapter( instance ))) continue;
        SetupDiRemoveDevice( set, &device );
    }
    SetupDiDestroyDeviceInfoList( set );
}

/* Create a DosDevices symlink <name> -> <unix_path> via the mount manager, so a
 * SPTI app that CreateFile()s the interface path reaches the sg device. Unlike
 * DefineDosDevice's object symlink (which targets \??\unix\... and is resolved
 * server-side, where \??\unix is unknown -> STATUS_OBJECT_PATH_NOT_FOUND), this
 * is a real dosdevices/ filesystem symlink resolved client-side by ntdll. See
 * BDT-BEDROCK docs/op175-debug. Passing a NULL unix_path removes the link. */
static void create_device_symlink( const WCHAR *name, const WCHAR *unix_path )
{
    struct mountmgr_device_symlink *input;
    int name_len, path_len;
    DWORD size, ret;
    char *buffer;
    HANDLE mgr;

    name_len = WideCharToMultiByte( CP_UNIXCP, 0, name, -1, NULL, 0, NULL, NULL );
    path_len = unix_path ? WideCharToMultiByte( CP_UNIXCP, 0, unix_path, -1, NULL, 0, NULL, NULL ) : 0;
    size = sizeof(*input) + name_len + path_len;
    if (!(buffer = calloc( 1, size ))) return;

    input = (struct mountmgr_device_symlink *)buffer;
    input->dev_offset = sizeof(*input);
    WideCharToMultiByte( CP_UNIXCP, 0, name, -1, buffer + input->dev_offset, name_len, NULL, NULL );
    if (unix_path)
    {
        input->dest_offset = sizeof(*input) + name_len;
        WideCharToMultiByte( CP_UNIXCP, 0, unix_path, -1, buffer + input->dest_offset, path_len, NULL, NULL );
    }

    mgr = CreateFileW( MOUNTMGR_DOS_DEVICE_NAME, GENERIC_READ | GENERIC_WRITE,
                       FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, 0 );
    if (mgr == INVALID_HANDLE_VALUE)
        WARN( "failed to open mount manager, error %lu\n", GetLastError() );
    else
    {
        if (!DeviceIoControl( mgr, IOCTL_MOUNTMGR_DEFINE_DEVICE_SYMLINK, buffer, size, NULL, 0, &ret, NULL ))
            WARN( "failed to link %s -> %s, error %lu\n",
                  debugstr_w(name), debugstr_w(unix_path), GetLastError() );
        CloseHandle( mgr );
    }
    free( buffer );
}

static void mark_interface_linked( const WCHAR *path, const GUID *guid )
{
    static const WCHAR key_prefix[] =
        L"System\\CurrentControlSet\\Control\\DeviceClasses\\";
    static const WCHAR key_infix[] = L"\\##?#";
    static const WCHAR key_suffix[] = L"\\#\\Control";
    WCHAR guid_str[39], *key_path;
    DWORD linked = 1;
    SIZE_T length;
    HKEY key;

    if (wcsncmp( path, L"\\\\?\\", 4 )) return;
    swprintf( guid_str, ARRAY_SIZE(guid_str),
              L"{%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x}",
              (unsigned long)guid->Data1, guid->Data2, guid->Data3,
              guid->Data4[0], guid->Data4[1], guid->Data4[2], guid->Data4[3],
              guid->Data4[4], guid->Data4[5], guid->Data4[6], guid->Data4[7] );
    length = ARRAY_SIZE(key_prefix) + ARRAY_SIZE(guid_str) + ARRAY_SIZE(key_infix)
             + wcslen( path + 4 ) + ARRAY_SIZE(key_suffix);
    if (!(key_path = malloc( length * sizeof(*key_path) ))) return;
    swprintf( key_path, length, L"%s%s%s%s%s", key_prefix, guid_str, key_infix, path + 4, key_suffix );
    if (!RegCreateKeyExW( HKEY_LOCAL_MACHINE, key_path, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL ))
    {
        RegSetValueExW( key, L"Linked", 0, REG_DWORD, (const BYTE *)&linked, sizeof(linked) );
        RegCloseKey( key );
    }
    free( key_path );
}

static void expose_tape_interface( HDEVINFO set, SP_DEVINFO_DATA *device, const struct tape_config *config )
{
    SP_DEVICE_INTERFACE_DATA iface = {sizeof(iface)};
    WCHAR *buffer, *path;

    if (!SetupDiCreateDeviceInterfaceW( set, device, &wine_tape_interface_guid, NULL, 0, &iface ))
    {
        WARN( "failed to create tape interface for %s, error %lu\n", debugstr_w(config->id), GetLastError() );
        return;
    }
    if (!(buffer = get_interface_path( set, &iface )))
    {
        WARN( "failed to get tape interface for %s, error %lu\n", debugstr_w(config->id), GetLastError() );
        return;
    }

    path = ((SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buffer)->DevicePath;
    mark_interface_linked( path, &wine_tape_interface_guid );
    create_device_symlink( path + 4, config->path );
    free( buffer );
}

/* Expose a GUID_DEVINTERFACE_STORAGEPORT interface on the SCSI adapter node.
 * SPTI applications (e.g. OP-175) locate the HBA by querying this interface on
 * the adapter via CM_Get_Device_Interface_List(); without it they never obtain
 * a port handle and report "no drive found". The interface is mapped to a Unix
 * sg device so the resulting handle services IOCTL_SCSI_GET_INQUIRY_DATA and
 * IOCTL_SCSI_PASS_THROUGH(_DIRECT) through ntdll's existing SG_IO path.
 *
 * NB: this maps the port to a single sg device. Representing multiple targets
 * behind one port requires target->sg routing in the IOCTL handler (see the
 * ntdll SCSI passthrough path); for the common one-drive-per-port layout this
 * mapping is sufficient. */
static void expose_storageport_interface( HDEVINFO set, SP_DEVINFO_DATA *adapter, const WCHAR *unix_path )
{
    SP_DEVICE_INTERFACE_DATA iface = {sizeof(iface)};
    WCHAR *buffer, *path;

    if (!SetupDiCreateDeviceInterfaceW( set, adapter, &wine_storageport_interface_guid, NULL, 0, &iface ))
    {
        WARN( "failed to create storage-port interface, error %lu\n", GetLastError() );
        return;
    }
    if (!(buffer = get_interface_path( set, &iface )))
    {
        WARN( "failed to get storage-port interface, error %lu\n", GetLastError() );
        return;
    }

    path = ((SP_DEVICE_INTERFACE_DETAIL_DATA_W *)buffer)->DevicePath;
    mark_interface_linked( path, &wine_storageport_interface_guid );
    create_device_symlink( path + 4, unix_path );
    free( buffer );
}

void install_scsi_devices(void)
{
    static const WCHAR adapter_desc[] = L"Wine SCSI adapter";
    static const WCHAR tape_desc_prefix[] = L"Wine SCSI tape device ";
    struct tape_config *devices;
    SP_DEVINFO_DATA adapter = {sizeof(adapter)}, tape = {sizeof(tape)};
    WCHAR instance[MAX_DEVICE_ID_LEN], location[128], *description;
    DWORD bus = 0, address;
    unsigned int count, i;
    HDEVINFO set;

    remove_scsi_devices();
    if (!(devices = read_tape_config( &count ))) return;
    if ((set = SetupDiCreateDeviceInfoList( NULL, NULL )) == INVALID_HANDLE_VALUE)
    {
        free_tape_config( devices, count );
        return;
    }

    if (!create_scsi_device( set, adapter_instance, &GUID_DEVCLASS_SCSIADAPTER, adapter_desc,
                             adapter_hardware_id, sizeof(adapter_hardware_id), &adapter )) goto done;

    /* Advertise the adapter as an openable SPTI storage port. */
    if (count) expose_storageport_interface( set, &adapter, devices[0].path );

    for (i = 0; i < count; i++)
    {
        swprintf( instance, ARRAY_SIZE(instance), L"SCSI\\SEQUENTIAL&VEN_WINE&PROD_RAW\\%s", devices[i].id );
        if (!(description = malloc( (ARRAY_SIZE(tape_desc_prefix) + wcslen( devices[i].id ) + 2) *
                                    sizeof(*description) )))
            continue;
        swprintf( description, ARRAY_SIZE(tape_desc_prefix) + wcslen( devices[i].id ) + 2,
                  L"%s(%s)", tape_desc_prefix, devices[i].id );
        if (!create_scsi_device( set, instance, &GUID_DEVCLASS_TAPEDRIVE, description,
                                 tape_hardware_id, sizeof(tape_hardware_id), &tape ))
        {
            free( description );
            continue;
        }
        free( description );

        SetupDiSetDevicePropertyW( set, &tape, &wine_device_parent_key, DEVPROP_TYPE_STRING,
                                  (const BYTE *)adapter_instance, sizeof(adapter_instance), 0 );
        swprintf( location, ARRAY_SIZE(location), L"Bus Number 0, Target ID %u, LUN 0", i );
        set_device_string_property( set, &tape, SPDRP_LOCATION_INFORMATION, location );
        SetupDiSetDeviceRegistryPropertyW( set, &tape, SPDRP_BUSNUMBER, (const BYTE *)&bus, sizeof(bus) );
        address = i;
        SetupDiSetDeviceRegistryPropertyW( set, &tape, SPDRP_ADDRESS, (const BYTE *)&address, sizeof(address) );
        SetupDiSetDeviceRegistryPropertyW( set, &tape, SPDRP_UI_NUMBER, (const BYTE *)&i, sizeof(i) );
        expose_tape_interface( set, &tape, &devices[i] );
    }

done:
    SetupDiDestroyDeviceInfoList( set );
    free_tape_config( devices, count );
}
