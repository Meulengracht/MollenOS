/** Copyright 2026, Philip Meulengracht. SPDX-License-Identifier: GPL-3.0-or-later */
#include "protocol_private.h"
#include <ddk/graphics/mapping.h>

static struct ctt_graphicsmappinginfo
__MappingInfoToWire(
    _In_    const struct GraphicsMappingInfo* info)
{
    struct ctt_graphicsmappinginfo wire = {
        .Address = info->Address,
        .Length = info->Length,
        .Buffer = __GraphicsObjectToWire(&info->Buffer)
    };
    return wire;
}

void
ctt_graphics_create_mapping_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    uint64_t                             creationId,
    _In_    const struct ctt_graphicsobjectref*  bufferRef)
{
    struct GraphicsRequest         request;
    struct GraphicsSessionRef      session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef       buffer = __GraphicsObjectFromWire(bufferRef);
    struct GraphicsObjectRef       mapping;
    struct GraphicsMappingInfo     info;
    struct ctt_graphicsobjectref   mappingResponse = { 0 };
    struct ctt_graphicsmappinginfo infoResponse = { 0 };
    oserr_t                        status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsMappingCreate(
            request.Service,
            &request.Caller,
            &session,
            creationId,
            &buffer,
            &mapping,
            &info
        );
    }
    if (status == OS_EOK) {
        mappingResponse = __GraphicsObjectToWire(&mapping);
        infoResponse = __MappingInfoToWire(&info);
    }
    // A lost reply does not undo the mapping. The client recovers the same
    // reference and address by repeating the request with the same ID.
    ctt_graphics_create_mapping_response(message, status, &mappingResponse, &infoResponse);
}

void
ctt_graphics_query_mapping_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  mappingRef)
{
    struct GraphicsRequest         request;
    struct GraphicsSessionRef      session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef       mapping = __GraphicsObjectFromWire(mappingRef);
    struct GraphicsMappingInfo     info;
    struct ctt_graphicsmappinginfo response = { 0 };
    oserr_t                        status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsMappingQuery(request.Service, &request.Caller, &session, &mapping, &info);
    }
    if (status == OS_EOK) {
        response = __MappingInfoToWire(&info);
    }
    ctt_graphics_query_mapping_response(message, status, &response);
}

void
ctt_graphics_release_mapping_invocation(
    _In_    struct gracht_message*               message,
    _In_    const struct ctt_graphicssessionref* sessionRef,
    _In_    const struct ctt_graphicsobjectref*  mappingRef)
{
    struct GraphicsRequest    request;
    struct GraphicsSessionRef session = __GraphicsSessionFromWire(sessionRef);
    struct GraphicsObjectRef  mapping = __GraphicsObjectFromWire(mappingRef);
    oserr_t                   status;

    status = GraphicsRequestBegin(message, &request);
    if (status == OS_EOK) {
        status = GraphicsMappingRelease(request.Service, &request.Caller, &session, &mapping);
    }
    ctt_graphics_release_mapping_response(message, status);
}
