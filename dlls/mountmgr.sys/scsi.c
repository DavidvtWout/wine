/*
 * SCSI ioctls implementation
 *
 * Copyright 1994 Martin Ayotte
 * Copyright 1999, 2001, 2003 Eric Pouech
 * Copyright 2000 Andreas Mohr
 * Copyright 2005 Ivan Leo Puoti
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

#if 0
#pragma makedep unix
#endif

#include "config.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#ifdef MAJOR_IN_MKDEV
# include <sys/mkdev.h>
#elif defined(MAJOR_IN_SYSMACROS)
# include <sys/sysmacros.h>
#endif
#include <sys/types.h>
#include <sys/ioctl.h>
#ifdef HAVE_SCSI_SG_H
# include <scsi/sg.h>
#endif
#ifdef HAVE_SCSI_SCSI_H
# include <scsi/scsi.h>
# undef REASSIGN_BLOCKS  /* avoid conflict with winioctl.h */
# undef FAILED           /* avoid conflict with winerror.h */
#endif
#ifdef HAVE_SCSI_SCSI_IOCTL_H
# include <scsi/scsi_ioctl.h>
#endif
#ifdef HAVE_LINUX_MAJOR_H
# include <linux/major.h>
#endif
#ifdef HAVE_SYS_SCSIIO_H
# include <sys/scsiio.h>
#endif
#ifdef __APPLE__
# include <sys/disk.h>
# include <IOKit/scsi/SCSITask.h>
# include <IOKit/scsi/SCSICmds_REQUEST_SENSE_Defs.h>
# define SENSEBUFLEN kSenseDefaultSize

typedef struct
{
    uint32_t attribute;
    uint32_t timeout;
    uint32_t response;
    uint32_t status;
    uint8_t direction;
    uint8_t cdbSize;
    uint8_t reserved0144[2];
    uint8_t cdb[16];
    void *buffer;
    uint64_t bufferSize;
    void *sense;
    uint64_t senseLen;
} dk_scsi_command_t;

typedef struct
{
    uint64_t bus;
    uint64_t port;
    uint64_t target;
    uint64_t lun;
} dk_scsi_identify_t;

#define DKIOCSCSICOMMAND _IOWR('d', 253, dk_scsi_command_t)
#define DKIOCSCSIIDENTIFY _IOR('d', 254, dk_scsi_identify_t)

#endif

#include "mountmgr.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(scsi);

typedef struct _SCSI_PASS_THROUGH32
{
    USHORT Length;
    UCHAR ScsiStatus;
    UCHAR PathId;
    UCHAR TargetId;
    UCHAR Lun;
    UCHAR CdbLength;
    UCHAR SenseInfoLength;
    UCHAR DataIn;
    ULONG DataTransferLength;
    ULONG TimeOutValue;
    ULONG DataBufferOffset;
    ULONG SenseInfoOffset;
    UCHAR Cdb[16];
} SCSI_PASS_THROUGH32;

static NTSTATUS scsi_pass_through( int fd, const SCSI_PASS_THROUGH *in_pkt,
                                   SCSI_PASS_THROUGH *out_pkt, unsigned int *ret_size )
{
#ifdef HAVE_SG_IO_HDR_T_INTERFACE_ID
    sg_io_hdr_t cmd;
#elif defined __APPLE__
    dk_scsi_command_t cmd;
    int ret;
#endif

    if (in_pkt->Length < sizeof(SCSI_PASS_THROUGH))
        return STATUS_BUFFER_TOO_SMALL;

    if (in_pkt->CdbLength > 16)
        return STATUS_INVALID_PARAMETER;

#ifdef SENSEBUFLEN
    if (in_pkt->SenseInfoLength > SENSEBUFLEN)
        return STATUS_INVALID_PARAMETER;
#endif

    if (in_pkt->DataTransferLength > 0 && in_pkt->DataBufferOffset < sizeof(SCSI_PASS_THROUGH))
        return STATUS_INVALID_PARAMETER;

#ifdef HAVE_SG_IO_HDR_T_INTERFACE_ID
    memset( &cmd, 0, sizeof(cmd) );

    cmd.interface_id = 'S';
    cmd.dxfer_len = in_pkt->DataTransferLength;
    cmd.cmd_len = in_pkt->CdbLength;
    cmd.cmdp = (unsigned char *)in_pkt->Cdb;
    cmd.mx_sb_len = in_pkt->SenseInfoLength;
    cmd.timeout = in_pkt->TimeOutValue * 1000;

    if (cmd.mx_sb_len > 0)
        cmd.sbp = (unsigned char *)out_pkt + in_pkt->SenseInfoOffset;

    switch (in_pkt->DataIn)
    {
    case SCSI_IOCTL_DATA_IN:
        cmd.dxferp = (char *)out_pkt + in_pkt->DataBufferOffset;
        cmd.dxfer_direction = SG_DXFER_FROM_DEV;
        break;
    case SCSI_IOCTL_DATA_OUT:
        cmd.dxferp = (char *)in_pkt + in_pkt->DataBufferOffset;
        cmd.dxfer_direction = SG_DXFER_TO_DEV;
        break;
    case SCSI_IOCTL_DATA_UNSPECIFIED:
        cmd.dxfer_direction = SG_DXFER_NONE;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    if (ioctl( fd, SG_IO, &cmd ))
        return errno_to_status( errno );

    out_pkt->ScsiStatus = cmd.status;
    out_pkt->DataTransferLength = in_pkt->DataTransferLength - cmd.resid;
    out_pkt->SenseInfoLength = cmd.sb_len_wr;
#elif defined(__APPLE__)
    memset( &cmd, 0, sizeof(cmd) );
    memcpy( cmd.cdb, in_pkt->Cdb, in_pkt->CdbLength );

    cmd.cdbSize = in_pkt->CdbLength;
    cmd.bufferSize = in_pkt->DataTransferLength;
    cmd.sense = (char *)out_pkt + in_pkt->SenseInfoOffset;
    cmd.senseLen = in_pkt->SenseInfoLength;
    cmd.timeout = in_pkt->TimeOutValue * 1000; /* in milliseconds */

    switch (in_pkt->DataIn)
    {
    case SCSI_IOCTL_DATA_OUT:
        cmd.buffer = (char *)in_pkt + in_pkt->DataBufferOffset;
        cmd.direction = kSCSIDataTransfer_FromInitiatorToTarget;
        break;
    case SCSI_IOCTL_DATA_IN:
        cmd.buffer = (char *)out_pkt + in_pkt->DataBufferOffset;
        cmd.direction = kSCSIDataTransfer_FromTargetToInitiator;
        break;
    case SCSI_IOCTL_DATA_UNSPECIFIED:
        cmd.direction = kSCSIDataTransfer_NoDataTransfer;
        break;
    default:
        return STATUS_INVALID_PARAMETER;
    }

    ret = ioctl( fd, DKIOCSCSICOMMAND, &cmd );

    if (cmd.response == kSCSIServiceResponse_SERVICE_DELIVERY_OR_TARGET_FAILURE)
    {
        /* Command failed */
        switch (cmd.status)
        {
        case kSCSITaskStatus_TaskTimeoutOccurred:
            return STATUS_TIMEOUT;
        case kSCSITaskStatus_ProtocolTimeoutOccurred:
            return STATUS_IO_TIMEOUT;
        case kSCSITaskStatus_DeviceNotResponding:
            return STATUS_DEVICE_BUSY;
        case kSCSITaskStatus_DeviceNotPresent:
            return STATUS_NO_SUCH_DEVICE;
        case kSCSITaskStatus_DeliveryFailure:
            return STATUS_DEVICE_PROTOCOL_ERROR;
        case kSCSITaskStatus_No_Status:
        default:
            return STATUS_UNSUCCESSFUL;
        }
    }

    if (cmd.status != kSCSITaskStatus_No_Status)
        out_pkt->ScsiStatus = cmd.status;

    if (ret)
        return errno_to_status( errno );

    /* FIXME: Update DataTransferLength and SenseInfoLength */
#else
    FIXME( "not implemented for this platform\n" );
    return STATUS_NOT_SUPPORTED;
#endif

    out_pkt->Length = sizeof(*out_pkt);
    out_pkt->CdbLength = in_pkt->CdbLength;
    out_pkt->DataIn = in_pkt->DataIn;
    out_pkt->TimeOutValue = in_pkt->TimeOutValue;
    out_pkt->DataBufferOffset = in_pkt->DataBufferOffset;
    out_pkt->SenseInfoOffset = in_pkt->SenseInfoOffset;
    memmove( out_pkt->Cdb, in_pkt->Cdb, sizeof(in_pkt->Cdb) );
    *ret_size = max( out_pkt->SenseInfoOffset + out_pkt->SenseInfoLength,
                     out_pkt->DataBufferOffset + out_pkt->DataTransferLength );
    return STATUS_SUCCESS;
}

static NTSTATUS scsi_pass_through_32( int fd, const SCSI_PASS_THROUGH32 *in_pkt32,
                                      SCSI_PASS_THROUGH32 *out_pkt32, unsigned int *ret_size )
{
    SCSI_PASS_THROUGH *pkt;
    NTSTATUS status;
    ULONG_PTR ptr;

    if (in_pkt32->Length < sizeof(SCSI_PASS_THROUGH32))
        return STATUS_BUFFER_TOO_SMALL;

    if (in_pkt32->CdbLength > sizeof(in_pkt32->Cdb))
        return STATUS_INVALID_PARAMETER;

    if (in_pkt32->DataTransferLength > 0)
    {
        if (in_pkt32->DataBufferOffset < sizeof(SCSI_PASS_THROUGH32))
            return STATUS_INVALID_PARAMETER;
        ptr = (ULONG_PTR)in_pkt32 + in_pkt32->DataBufferOffset;
        if (ptr < (ULONG_PTR)in_pkt32)
            return STATUS_INVALID_PARAMETER;
        if ((ptr + in_pkt32->DataTransferLength) < ptr)
            return STATUS_INVALID_PARAMETER;
    }

    if (in_pkt32->SenseInfoLength > 0)
    {
        if (in_pkt32->SenseInfoOffset < sizeof(SCSI_PASS_THROUGH32))
            return STATUS_INVALID_PARAMETER;
        ptr = (ULONG_PTR)in_pkt32 + in_pkt32->SenseInfoOffset;
        if (ptr < (ULONG_PTR)in_pkt32)
            return STATUS_INVALID_PARAMETER;
        if ((ptr + in_pkt32->SenseInfoLength) < ptr)
            return STATUS_INVALID_PARAMETER;
    }

    if (!(pkt = calloc( 1, sizeof(SCSI_PASS_THROUGH) + in_pkt32->SenseInfoLength + in_pkt32->DataTransferLength )))
        return STATUS_NO_MEMORY;

    pkt->Length = sizeof(SCSI_PASS_THROUGH);
    pkt->CdbLength = in_pkt32->CdbLength;
    pkt->SenseInfoLength = in_pkt32->SenseInfoLength;
    pkt->DataIn = in_pkt32->DataIn;
    pkt->DataTransferLength = in_pkt32->DataTransferLength;
    pkt->TimeOutValue = in_pkt32->TimeOutValue;
    pkt->DataBufferOffset = sizeof(SCSI_PASS_THROUGH) + in_pkt32->SenseInfoLength;
    pkt->SenseInfoOffset = sizeof(SCSI_PASS_THROUGH);
    memcpy( pkt->Cdb, in_pkt32->Cdb, sizeof(pkt->Cdb) );
    if (pkt->DataIn == SCSI_IOCTL_DATA_OUT)
        memcpy( (char *)pkt + pkt->DataBufferOffset,
                (const char *)in_pkt32 + in_pkt32->DataBufferOffset,
                in_pkt32->DataTransferLength );

    if ((status = scsi_pass_through( fd, pkt, pkt, ret_size )))
        goto done;

    out_pkt32->Length = sizeof(SCSI_PASS_THROUGH32);
    out_pkt32->ScsiStatus = pkt->ScsiStatus;
    out_pkt32->PathId = pkt->PathId;
    out_pkt32->TargetId = pkt->TargetId;
    out_pkt32->Lun = pkt->Lun;
    out_pkt32->CdbLength = pkt->CdbLength;
    out_pkt32->SenseInfoLength = pkt->SenseInfoLength;
    out_pkt32->DataIn = pkt->DataIn;
    out_pkt32->DataTransferLength = pkt->DataTransferLength;
    out_pkt32->TimeOutValue = pkt->TimeOutValue;
    out_pkt32->DataBufferOffset = in_pkt32->DataBufferOffset;
    out_pkt32->SenseInfoOffset = in_pkt32->SenseInfoOffset;
    memcpy(out_pkt32->Cdb, pkt->Cdb, sizeof(out_pkt32->Cdb));
    memcpy( (char *)out_pkt32 + out_pkt32->SenseInfoOffset,
            (const char *)pkt + pkt->SenseInfoOffset, pkt->SenseInfoLength );
    if (pkt->DataIn == SCSI_IOCTL_DATA_IN)
        memcpy( (char *)out_pkt32 + out_pkt32->DataBufferOffset,
                (const char *)pkt + pkt->DataBufferOffset, pkt->DataTransferLength );
    *ret_size = max( out_pkt32->SenseInfoOffset + out_pkt32->SenseInfoLength,
                     out_pkt32->DataBufferOffset + out_pkt32->DataTransferLength );

done:
    free( pkt );
    return status;
}

static NTSTATUS scsi_get_address( int fd, SCSI_ADDRESS *address )
{
#if defined(linux)
    struct stat st;

    if (fstat( fd, &st ) == -1)
        return errno_to_status( errno );
    if (!S_ISBLK(st.st_mode))
        return STATUS_INVALID_DEVICE_REQUEST;
    memset( address, 0, sizeof(SCSI_ADDRESS) );
    address->Length = sizeof(SCSI_ADDRESS);
    switch (major( st.st_rdev ))
    {
    case IDE0_MAJOR: address->PortNumber = 0; break;
    case IDE1_MAJOR: address->PortNumber = 1; break;
    case IDE2_MAJOR: address->PortNumber = 2; break;
    case IDE3_MAJOR: address->PortNumber = 3; break;
    case IDE4_MAJOR: address->PortNumber = 4; break;
    case IDE5_MAJOR: address->PortNumber = 5; break;
    case IDE6_MAJOR: address->PortNumber = 6; break;
    case IDE7_MAJOR: address->PortNumber = 7; break;
    default: address->PathId = 1; break;
    }

    if (address->PathId == 0)
        address->TargetId = (minor( st.st_rdev ) >> 6);
    else
    {
#ifdef SCSI_IOCTL_GET_IDLUN
        __u32 idlun[2];
        if (ioctl( fd, SCSI_IOCTL_GET_IDLUN, idlun ) != -1)
        {
            address->PathId = (idlun[0] >> 24) & 0xff;
            address->PortNumber = ((idlun[0] >> 16) & 0xff) + 2;
            address->TargetId = idlun[0] & 0xff;
            address->Lun = (idlun[0] >> 8) & 0xff;
        }
        else
#endif
        {
            WARN( "CD-ROM device (%u, %u) not supported\n", major( st.st_rdev ), minor( st.st_rdev ));
            return STATUS_NOT_SUPPORTED;
        }
    }
    return STATUS_SUCCESS;
#elif defined(__NetBSD__)
    struct scsi_addr addr;

    if (ioctl( fd, SCIOCIDENTIFY, &addr ) == -1)
        return errno_to_status( errno );
    switch (addr.type)
    {
    case TYPE_SCSI:
        address->PathId = 1;
        address->PortNumber = addr.addr.scsi.scbus;
        address->TargetId = addr.addr.scsi.target;
        address->Lun = addr.addr.scsi.lun;
        return STATUS_SUCCESS;
    case TYPE_ATAPI:
        address->PathId = 0;
        address->PortNumber = addr.addr.atapi.atbus;
        address->TargetId = addr.addr.atapi.drive;
        address->Lun = 0;
        return STATUS_SUCCESS;
    default:
        FIXME( "unhandled type %#x\n", addr.type );
        return STATUS_NOT_IMPLEMENTED;
    }
#elif defined(__APPLE__)
    dk_scsi_identify_t addr;

    if (ioctl( fd, DKIOCSCSIIDENTIFY, &addr ) == -1)
        return errno_to_status( errno );
    address->PathId = addr.bus;
    address->PortNumber = addr.port;
    address->TargetId = addr.target;
    address->Lun = addr.lun;
    return STATUS_SUCCESS;
#else
    FIXME( "not implemented for this platform\n" );
    return STATUS_NOT_IMPLEMENTED;
#endif
}

static NTSTATUS scsi_get_capabilities( int fd, IO_SCSI_CAPABILITIES *caps )
{
#ifdef SG_SCATTER_SZ
    caps->Length = sizeof(*caps);
    caps->MaximumTransferLength = SG_SCATTER_SZ; /* FIXME */
    caps->MaximumPhysicalPages = SG_SCATTER_SZ / 0x1000;
    caps->SupportedAsynchronousEvents = TRUE;
    caps->AlignmentMask = 0x1000;
    caps->TaggedQueuing = FALSE; /* we could check that it works and answer TRUE */
    caps->AdapterScansDown = FALSE; /* FIXME ? */
    caps->AdapterUsesPio = FALSE; /* FIXME ? */
    return STATUS_SUCCESS;
#elif defined __APPLE__
    uint64_t bytesr, bytesw, align;

    if (ioctl( fd, DKIOCGETMAXBYTECOUNTREAD, &bytesr ) ||
        ioctl( fd, DKIOCGETMAXBYTECOUNTWRITE, &bytesw ) ||
        ioctl( fd, DKIOCGETMINSEGMENTALIGNMENTBYTECOUNT, &align ))
        return errno_to_status( errno );
    caps->Length = sizeof(*caps);
    caps->MaximumTransferLength = min( bytesr, bytesw );
    caps->MaximumPhysicalPages = caps->MaximumTransferLength / 0x1000;
    caps->SupportedAsynchronousEvents = TRUE;
    caps->AlignmentMask = align - 1;
    caps->TaggedQueuing = FALSE; /* we could check that it works and answer TRUE */
    caps->AdapterScansDown = FALSE; /* FIXME ? */
    caps->AdapterUsesPio = FALSE; /* FIXME ? */
    return STATUS_SUCCESS;
#else
    FIXME( "not implemented for this platform\n" );
    return STATUS_NOT_IMPLEMENTED;
#endif
}

#define INQ_CMD_LEN 6
#define INQ_REPLY_LEN 36

static NTSTATUS scsi_get_inquiry_data( int fd, const SCSI_ADDRESS *address, unsigned int size,
                                       SCSI_ADAPTER_BUS_INFO *info, unsigned int *ret_size )
{
#ifdef HAVE_SG_IO_HDR_T_INTERFACE_ID
    UCHAR inquiry[INQ_CMD_LEN] = {INQUIRY, 0, 0, 0, INQ_REPLY_LEN, 0};
    SCSI_INQUIRY_DATA *inq_data;
    unsigned int needed_size;
    UCHAR sense_buffer[32];
    SCSI_ADDRESS unix_address;
    sg_io_hdr_t cmd;
    NTSTATUS status;
    int version;

    needed_size = offsetof( SCSI_ADAPTER_BUS_INFO, BusData[1] );
    needed_size += offsetof( SCSI_INQUIRY_DATA, InquiryData[INQ_REPLY_LEN] );
    needed_size = (needed_size + 3) & ~3;
    if (size < needed_size)
        return STATUS_INVALID_PARAMETER;

    /* Check we have a SCSI device and a supported driver */
    if (ioctl( fd, SG_GET_VERSION_NUM, &version ))
        return errno_to_status( errno );
    if (version < 30000)
        return STATUS_NOT_SUPPORTED;

    /* FIXME: Enumerate devices on the bus */
    info->NumberOfBuses = 1;
    info->BusData[0].NumberOfLogicalUnits = 1;
    info->BusData[0].InquiryDataOffset = sizeof(SCSI_ADAPTER_BUS_INFO);

    inq_data = (SCSI_INQUIRY_DATA *)&info->BusData[1];

    memset( &cmd, 0, sizeof(cmd) );
    cmd.interface_id = 'S';
    cmd.cmd_len = sizeof(inquiry);
    cmd.mx_sb_len = sizeof(sense_buffer);
    cmd.dxfer_direction = SG_DXFER_FROM_DEV;
    cmd.dxfer_len = INQ_REPLY_LEN;
    cmd.dxferp = inq_data->InquiryData;
    cmd.cmdp = inquiry;
    cmd.sbp = sense_buffer;
    cmd.timeout = 1000;

    if (ioctl( fd, SG_IO, &cmd ))
        WARN( "failed to send SCSI command: %s\n", strerror( errno ));

    if (!address)
    {
        if ((status = scsi_get_address( fd, &unix_address )))
            return status;
        address = &unix_address;
    }
    info->BusData[0].InitiatorBusId = address->PortNumber;
    inq_data->PathId = address->PathId;
    inq_data->TargetId = address->TargetId;
    inq_data->Lun = address->Lun;
    inq_data->DeviceClaimed = TRUE;
    inq_data->InquiryDataLength = INQ_REPLY_LEN;
    inq_data->NextInquiryDataOffset = 0;
    *ret_size = needed_size;
    return STATUS_SUCCESS;
#else
    FIXME( "not implemented for this platform\n" );
    return STATUS_NOT_SUPPORTED;
#endif
}

/* Handle the IOCTL_SCSI_* requests common to all SCSI devices on the Unix
 * device opened as fd. If address is NULL, the address of the Unix device is
 * reported. */
NTSTATUS scsi_ioctl( int fd, const SCSI_ADDRESS *address, unsigned int code,
                     const void *input, unsigned int input_size, void *output,
                     unsigned int output_size, int wow64, unsigned int *ret_size )
{
    switch (code)
    {
        case IOCTL_SCSI_GET_ADDRESS:
            if (output_size < sizeof(SCSI_ADDRESS))
                return STATUS_BUFFER_TOO_SMALL;
            *ret_size = sizeof(SCSI_ADDRESS);
            if (!address)
                return scsi_get_address( fd, output );
            memcpy( output, address, sizeof(SCSI_ADDRESS) );
            return STATUS_SUCCESS;

        case IOCTL_SCSI_GET_CAPABILITIES:
            if (output_size < sizeof(IO_SCSI_CAPABILITIES))
                return STATUS_BUFFER_TOO_SMALL;
            *ret_size = sizeof(IO_SCSI_CAPABILITIES);
            return scsi_get_capabilities( fd, output );

        case IOCTL_SCSI_GET_INQUIRY_DATA:
            return scsi_get_inquiry_data( fd, address, output_size, output, ret_size );

        case IOCTL_SCSI_PASS_THROUGH:
            if (wow64)
            {
                if (input_size < sizeof(SCSI_PASS_THROUGH32))
                    return STATUS_INVALID_PARAMETER;
                if (output_size < sizeof(SCSI_PASS_THROUGH32))
                    return STATUS_BUFFER_TOO_SMALL;
                return scsi_pass_through_32( fd, input, output, ret_size );
            }
            else
            {
                if (input_size < sizeof(SCSI_PASS_THROUGH))
                    return STATUS_INVALID_PARAMETER;
                if (output_size < sizeof(SCSI_PASS_THROUGH))
                    return STATUS_BUFFER_TOO_SMALL;
                return scsi_pass_through( fd, input, output, ret_size );
            }

        default:
            FIXME("Unsupported ioctl %#x (device=%#x access=%#x func=%#x method=%#x)\n",
                  code, code >> 16, (code >> 14) & 3, (code >> 2) & 0xfff, code & 3);
            return STATUS_NOT_SUPPORTED;
    }
}

struct scsi_device
{
    int fd;
};

NTSTATUS scsi_device_open( void *args )
{
    struct scsi_device_open_params *params = args;
    struct scsi_device *device;

    if (!(device = malloc( sizeof(*device) )))
        return STATUS_NO_MEMORY;

    /* Commands that write to the device need write access. */
    if ((device->fd = open( params->unix_device, O_RDWR | O_NONBLOCK )) < 0)
    {
        NTSTATUS status = errno_to_status( errno );

        WARN( "failed to open %s: %s\n", debugstr_a(params->unix_device), strerror( errno ) );
        free( device );
        return status;
    }

    params->device = device;
    return STATUS_SUCCESS;
}

NTSTATUS scsi_device_close( void *args )
{
    struct scsi_device *device = args;

    close( device->fd );
    free( device );
    return STATUS_SUCCESS;
}

NTSTATUS scsi_device_ioctl( void *args )
{
    struct scsi_device_ioctl_params *params = args;

    TRACE( "ioctl %#x\n", params->code );

    params->ret_size = 0;
    return scsi_ioctl( params->device->fd, params->address, params->code, params->input,
                       params->input_size, params->output, params->output_size,
                       params->wow64, &params->ret_size );
}
