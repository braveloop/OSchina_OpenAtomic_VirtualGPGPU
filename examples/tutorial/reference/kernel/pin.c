#include "pin.h"
#include "usercopy.h"

struct TuHostPin {
    TuTask *owner;
    u64 user_va;
    u64 bytes;
    u64 physical_pages[TU_PIN_PAGE_LIMIT];
    u32 page_indices[TU_PIN_PAGE_LIMIT];
    u32 generation;
    u32 owner_slot;
    u32 owner_generation;
    u32 page_count;
    u32 access;
    u32 uses;
    bool active;
};

static TuHostPin tu_pins[TU_PIN_CAPACITY];

static TuHostPin *tu_pin_owned(TuTask *owner, u64 handle)
{
    u32 slot = (u32)handle;
    u32 generation = (u32)(handle >> 32);
    TuHostPin *pin;

    if (!owner || !slot || slot > TU_PIN_CAPACITY || !generation)
        return NULL;
    pin = &tu_pins[slot - 1U];
    if (!pin->active || pin->generation != generation ||
        pin->owner_slot != owner->slot ||
        pin->owner_generation != owner->generation)
        return NULL;
    return pin;
}

static void tu_pin_dispose(TuHostPin *pin)
{
    TuTask *owner = pin->owner;

    for (u32 i = 0; i < pin->page_count; ++i) {
        u32 index = pin->page_indices[i];

        if (index >= owner->page_count || !owner->pin_refs[index])
            panic("tutorial host pin reference underflow");
        --owner->pin_refs[index];
    }
    pin->owner = NULL;
    pin->active = false;
}

int tu_pin_register(TuTask *owner, u64 user_va, u64 bytes,
                    u32 access, u64 *handle)
{
    TuHostPin *pin = NULL;
    u64 first, end;
    u64 pages;
    u32 count;

    if (!owner || !handle || !bytes || user_va >= MAXVA ||
        bytes > MAXVA - user_va ||
        (access != TU_HOST_ACCESS_READ &&
         access != (TU_HOST_ACCESS_READ | TU_HOST_ACCESS_WRITE)))
        return TU_UAPI_INVALID;
    *handle = 0;
    first = PGROUNDDOWN(user_va);
    end = PGROUNDDOWN(user_va + bytes - 1U);
    pages = (end - first) / PAGE_SIZE + 1U;
    if (pages > TU_PIN_PAGE_LIMIT)
        return TU_UAPI_INVALID;
    count = (u32)pages;
    for (u32 i = 0; i < TU_PIN_CAPACITY; ++i) {
        TuHostPin *other = &tu_pins[i];

        if (other->active && other->owner_slot == owner->slot &&
            other->owner_generation == owner->generation &&
            user_va < other->user_va + other->bytes &&
            other->user_va < user_va + bytes)
            return TU_UAPI_BUSY;
        if (!pin && !other->active && other->generation != ~0U)
            pin = other;
    }
    if (!pin)
        return TU_UAPI_NO_MEMORY;
    for (u32 i = 0; i < count; ++i) {
        u64 physical;
        u32 index;
        u8 flags = access & TU_HOST_ACCESS_WRITE ? PTE_W : PTE_R;

        if (tu_user_resolve_page(&owner->user_table,
                                  first + (u64)i * PAGE_SIZE,
                                  flags, &physical) != 0)
            return TU_UAPI_FAULT;
        for (index = 0; index < owner->page_count; ++index)
            if (owner->pages[index].phys_addr == physical &&
                owner->page_kind[index] == TU_PAGE_USER)
                break;
        if (index == owner->page_count)
            return TU_UAPI_FAULT;
        u32 same_page = 1U;

        for (u32 prior = 0; prior < i; ++prior)
            if (pin->page_indices[prior] == index)
                ++same_page;
        if (owner->pin_refs[index] > ~0U - same_page)
            return TU_UAPI_NO_MEMORY;
        pin->physical_pages[i] = physical;
        pin->page_indices[i] = index;
    }
    for (u32 i = 0; i < count; ++i)
        ++owner->pin_refs[pin->page_indices[i]];
    pin->generation++;
    pin->owner = owner;
    pin->owner_slot = owner->slot;
    pin->owner_generation = owner->generation;
    pin->user_va = user_va;
    pin->bytes = bytes;
    pin->page_count = count;
    pin->access = access;
    pin->uses = 0;
    pin->active = true;
    *handle = ((u64)pin->generation << 32) |
              (u32)(pin - tu_pins + 1U);
    return TU_UAPI_OK;
}

int tu_pin_unregister(TuTask *owner, u64 handle)
{
    TuHostPin *pin = tu_pin_owned(owner, handle);

    if (!pin)
        return TU_UAPI_STALE;
    if (pin->uses)
        return TU_UAPI_BUSY;
    tu_pin_dispose(pin);
    return TU_UAPI_OK;
}

int tu_pin_acquire(TuTask *owner, u64 handle, u64 offset, u64 bytes,
                   u32 required_access, TuHostPin **out)
{
    TuHostPin *pin = tu_pin_owned(owner, handle);

    if (!out || !bytes || (required_access != TU_HOST_ACCESS_READ &&
                           required_access != TU_HOST_ACCESS_WRITE))
        return TU_UAPI_INVALID;
    *out = NULL;
    if (!pin)
        return TU_UAPI_STALE;
    if ((pin->access & required_access) != required_access ||
        offset > pin->bytes || bytes > pin->bytes - offset)
        return TU_UAPI_INVALID;
    if (pin->uses == ~0U)
        return TU_UAPI_NO_MEMORY;
    ++pin->uses;
    *out = pin;
    return TU_UAPI_OK;
}

void tu_pin_put(TuHostPin *pin)
{
    if (!pin || !pin->active || !pin->uses)
        panic("tutorial host pin use underflow");
    --pin->uses;
}

int tu_pin_segment(TuHostPin *pin, u64 offset, u64 remaining,
                   u64 *gpa, u32 *chunk)
{
    u64 position;
    u32 index;
    u32 in_page;

    if (!pin || !pin->active || !pin->uses || !gpa || !chunk ||
        !remaining || offset >= pin->bytes || remaining > pin->bytes - offset)
        return TU_UAPI_INVALID;
    position = (pin->user_va & (PAGE_SIZE - 1U)) + offset;
    index = (u32)(position / PAGE_SIZE);
    in_page = (u32)(position & (PAGE_SIZE - 1U));
    if (index >= pin->page_count)
        return TU_UAPI_EXECUTION;
    *gpa = pin->physical_pages[index] + in_page;
    *chunk = remaining < PAGE_SIZE - in_page ?
             (u32)remaining : (u32)(PAGE_SIZE - in_page);
    return TU_UAPI_OK;
}

int tu_pin_drop_owner(TuTask *owner)
{
    if (!owner)
        return TU_UAPI_INVALID;
    for (u32 i = 0; i < TU_PIN_CAPACITY; ++i)
        if (tu_pins[i].active && tu_pins[i].owner_slot == owner->slot &&
            tu_pins[i].owner_generation == owner->generation &&
            tu_pins[i].uses)
            return TU_UAPI_BUSY;
    for (u32 i = 0; i < TU_PIN_CAPACITY; ++i)
        if (tu_pins[i].active && tu_pins[i].owner_slot == owner->slot &&
            tu_pins[i].owner_generation == owner->generation)
            tu_pin_dispose(&tu_pins[i]);
    return TU_UAPI_OK;
}
