/*
 * SCSI tape devices
 *
 * Copyright 2026 David van 't Wout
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

#include <stdlib.h>

#include "mountmgr.h"
#include "winreg.h"
#include "winnls.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mountmgr);

#define MAX_TAPE_DEVICES 256

/* Each configured tape is exposed as \Device\TapeN and as a SCSI adapter
 * \Device\ScsiPortN with that tape as its only target, both passing SCSI
 * requests through to the same Unix SCSI generic device. */
struct tape_device
{
    char        *unix_device;  /* Unix SCSI generic device path */
    SCSI_ADDRESS address;      /* address of the tape on its adapter */
};

struct tape_config
{
    WCHAR name[MAX_PATH];
    char  unix_device[MAX_PATH];
};

static int __cdecl compare_tape_config( const void *left, const void *right )
{
    return wcsicmp( ((const struct tape_config *)left)->name, ((const struct tape_config *)right)->name );
}

static NTSTATUS WINAPI tape_create( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    struct tape_device *dev = device->DeviceExtension;
    struct scsi_device_open_params params = { .unix_device = dev->unix_device };
    NTSTATUS status;

    if (!(status = MOUNTMGR_CALL( scsi_device_open, &params )))
        stack->FileObject->FsContext = params.device;

    irp->IoStatus.Status = status;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

static NTSTATUS WINAPI tape_close( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    NTSTATUS status = MOUNTMGR_CALL( scsi_device_close, stack->FileObject->FsContext );

    irp->IoStatus.Status = status;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

static NTSTATUS query_property( IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    STORAGE_PROPERTY_QUERY *query = irp->AssociatedIrp.SystemBuffer;
    ULONG size = stack->Parameters.DeviceIoControl.OutputBufferLength;
    STORAGE_DEVICE_DESCRIPTOR descriptor =
    {
        .Version = sizeof(descriptor),
        .Size = sizeof(descriptor),
        .DeviceType = SCSI_TAPE_PERIPHERAL,
        .RemovableMedia = TRUE,
        .BusType = BusTypeScsi,
    };

    if (stack->Parameters.DeviceIoControl.InputBufferLength < sizeof(*query))
        return STATUS_INVALID_PARAMETER;
    if (query->PropertyId != StorageDeviceProperty || query->QueryType != PropertyStandardQuery)
    {
        FIXME( "unsupported property %#x query %#x\n", query->PropertyId, query->QueryType );
        return STATUS_NOT_SUPPORTED;
    }
    if (size < sizeof(STORAGE_DESCRIPTOR_HEADER))
        return STATUS_INVALID_PARAMETER;

    size = min( size, sizeof(descriptor) );
    memcpy( irp->AssociatedIrp.SystemBuffer, &descriptor, size );
    irp->IoStatus.Information = size;
    return STATUS_SUCCESS;
}

/* SCSI commands such as a rewind or an erase can take hours, so they run on a
 * thread pool instead of blocking the driver. */
static void WINAPI tape_ioctl_callback( TP_CALLBACK_INSTANCE *instance, void *context )
{
    IRP *irp = context;
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    struct tape_device *dev = stack->DeviceObject->DeviceExtension;
    struct scsi_device_ioctl_params params =
    {
        .device = stack->FileObject->FsContext,
        .address = &dev->address,
        .code = stack->Parameters.DeviceIoControl.IoControlCode,
        .input = irp->AssociatedIrp.SystemBuffer,
        .output = irp->UserBuffer,
        .input_size = stack->Parameters.DeviceIoControl.InputBufferLength,
        .output_size = stack->Parameters.DeviceIoControl.OutputBufferLength,
    };

#ifdef _WIN64
    params.wow64 = IoIs32bitProcess( irp );
#endif

    irp->IoStatus.Status = MOUNTMGR_CALL( scsi_device_ioctl, &params );
    irp->IoStatus.Information = params.ret_size;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
}

static NTSTATUS WINAPI tape_ioctl( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    NTSTATUS status;

    TRACE( "ioctl %#lx insize %lu outsize %lu\n",
           stack->Parameters.DeviceIoControl.IoControlCode,
           stack->Parameters.DeviceIoControl.InputBufferLength,
           stack->Parameters.DeviceIoControl.OutputBufferLength );

    switch (stack->Parameters.DeviceIoControl.IoControlCode)
    {
    case IOCTL_STORAGE_QUERY_PROPERTY:
        status = query_property( irp );
        break;
    default:
        if (TrySubmitThreadpoolCallback( tape_ioctl_callback, irp, NULL ))
            return (irp->IoStatus.Status = STATUS_PENDING);
        status = STATUS_NO_MEMORY;
        break;
    }

    irp->IoStatus.Status = status;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

static void create_tape_device( DRIVER_OBJECT *driver, unsigned int index, const char *unix_device )
{
    static const struct
    {
        const WCHAR *name;
        const WCHAR *link;
        DEVICE_TYPE  type;
    }
    devices[] =
    {
        { L"\\Device\\Tape%u",     L"\\??\\Tape%u",  FILE_DEVICE_TAPE },
        { L"\\Device\\ScsiPort%u", L"\\??\\Scsi%u:", FILE_DEVICE_CONTROLLER },
    };
    WCHAR name_buffer[32], link_buffer[32];
    UNICODE_STRING name, link;
    struct tape_device *dev;
    DEVICE_OBJECT *dev_obj;
    NTSTATUS status;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(devices); i++)
    {
        swprintf( name_buffer, ARRAY_SIZE(name_buffer), devices[i].name, index );
        RtlInitUnicodeString( &name, name_buffer );
        if ((status = IoCreateDevice( driver, sizeof(*dev), &name, devices[i].type, 0, FALSE, &dev_obj )))
        {
            FIXME( "IoCreateDevice %s got %#lx\n", debugstr_w(name.Buffer), status );
            continue;
        }

        dev = dev_obj->DeviceExtension;
        dev->unix_device = strdup( unix_device );
        memset( &dev->address, 0, sizeof(dev->address) );
        dev->address.Length = sizeof(dev->address);
        dev->address.PortNumber = index;

        swprintf( link_buffer, ARRAY_SIZE(link_buffer), devices[i].link, index );
        RtlInitUnicodeString( &link, link_buffer );
        IoCreateSymbolicLink( &link, &name );
        TRACE( "created %s for %s\n", debugstr_w(name.Buffer), debugstr_a(unix_device) );
    }
}

/* driver entry point for the tape driver */
NTSTATUS WINAPI tape_driver_entry( DRIVER_OBJECT *driver, UNICODE_STRING *path )
{
    struct tape_config *config;
    WCHAR unix_device[MAX_PATH];
    DWORD name_len, size, type;
    unsigned int i, count = 0;
    HKEY key;

    driver->MajorFunction[IRP_MJ_CREATE] = tape_create;
    driver->MajorFunction[IRP_MJ_CLOSE] = tape_close;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = tape_ioctl;

    /* @@ Wine registry key: HKLM\Software\Wine\Scsi\TapeDevices */
    if (RegOpenKeyExW( HKEY_LOCAL_MACHINE, L"Software\\Wine\\Scsi\\TapeDevices", 0, KEY_QUERY_VALUE, &key ))
        return STATUS_SUCCESS;

    if (!(config = calloc( MAX_TAPE_DEVICES, sizeof(*config) )))
    {
        RegCloseKey( key );
        return STATUS_NO_MEMORY;
    }

    for (i = 0; count < MAX_TAPE_DEVICES; i++)
    {
        name_len = ARRAY_SIZE(config[count].name);
        size = sizeof(unix_device);
        if (RegEnumValueW( key, i, config[count].name, &name_len, NULL, &type,
                           (BYTE *)unix_device, &size ) != ERROR_SUCCESS)
            break;
        if (type != REG_SZ || unix_device[0] != '/' ||
            !WideCharToMultiByte( CP_UNIXCP, WC_ERR_INVALID_CHARS, unix_device, -1,
                                  config[count].unix_device, sizeof(config[count].unix_device), NULL, NULL ))
        {
            WARN( "ignoring tape %s\n", debugstr_w(config[count].name) );
            continue;
        }
        count++;
    }
    RegCloseKey( key );

    /* Number the devices in the order of their names, as wineboot does when it
     * registers them. */
    qsort( config, count, sizeof(*config), compare_tape_config );
    for (i = 0; i < count; i++)
        create_tape_device( driver, i, config[i].unix_device );

    free( config );
    return STATUS_SUCCESS;
}
