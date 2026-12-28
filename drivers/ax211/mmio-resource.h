#pragma once
static inline int ExclusiveMmio(PCM_PARTIAL_RESOURCE_DESCRIPTOR d)
{
    return d->Type == CmResourceTypeMemory &&
        (d->ShareDisposition == CmResourceShareDeviceExclusive ||
         d->ShareDisposition == CmResourceShareDriverExclusive) &&
        !(d->Flags & (CM_RESOURCE_MEMORY_READ_ONLY | CM_RESOURCE_MEMORY_WRITE_ONLY |
                     CM_RESOURCE_MEMORY_PREFETCHABLE | CM_RESOURCE_MEMORY_COMBINEDWRITE |
                     CM_RESOURCE_MEMORY_CACHEABLE));
}
