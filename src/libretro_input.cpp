// What a core says about its input, stored as data (controller types, input
// descriptors), and what the frontend's input answers a core that asks for it
// (libretro_input_read).

#include "libretro_input.h"

#include <cstdio>
#include <cstring>

// A core that forgets the terminating entry would make us read forever:
// stop at a number no real core comes near.
constexpr uint32_t CONTROLLER_PORTS_LIMIT = 64;
constexpr uint32_t DESCRIPTORS_LIMIT      = 4096;

static void copy_text(char* out, const char* text)
{
    std::snprintf(out, LIBRETRO_INPUT_TEXT_MAX, "%s", text != nullptr ? text : "");
}

uint32_t libretro_input_store_controllers(LibretroInputInfo* info, const retro_controller_info* controllers)
{
    for (uint32_t p = 0; p < LIBRETRO_MAX_PORTS; p++)
    {
        info->ports[p] = LibretroPortControllers{};
    }
    uint32_t described = 0;
    while (described < CONTROLLER_PORTS_LIMIT && controllers[described].types != nullptr)
    {
        if (described < LIBRETRO_MAX_PORTS)
        {
            LibretroPortControllers* port = &info->ports[described];
            unsigned count = controllers[described].num_types;
            for (unsigned t = 0; t < count && port->count < LIBRETRO_CONTROLLER_TYPES_MAX; t++)
            {
                LibretroControllerType* type = &port->types[port->count];
                type->id = controllers[described].types[t].id;
                copy_text(type->description, controllers[described].types[t].desc);
                port->count++;
            }
        }
        described++;
    }
    info->port_count = described < LIBRETRO_MAX_PORTS ? described : LIBRETRO_MAX_PORTS;
    info->controller_serial++;
    return described;
}

uint32_t libretro_input_store_descriptors(LibretroInputInfo* info, const retro_input_descriptor* descriptors)
{
    info->descriptor_count = 0;
    uint32_t sent = 0;
    while (sent < DESCRIPTORS_LIMIT && descriptors[sent].description != nullptr)
    {
        if (info->descriptor_count < LIBRETRO_INPUT_DESCRIPTORS_MAX)
        {
            LibretroInputDescriptor* out = &info->descriptors[info->descriptor_count];
            out->port = descriptors[sent].port;
            out->device = descriptors[sent].device;
            out->index = descriptors[sent].index;
            out->id = descriptors[sent].id;
            copy_text(out->description, descriptors[sent].description);
            info->descriptor_count++;
        }
        sent++;
    }
    info->descriptor_serial++;
    return sent;
}

const char* libretro_input_controller_name(const LibretroInputInfo* info, unsigned port, unsigned device)
{
    if (port >= info->port_count)
    {
        return nullptr;
    }
    const LibretroPortControllers* controllers = &info->ports[port];
    for (uint32_t t = 0; t < controllers->count; t++)
    {
        if (controllers->types[t].id == device)
        {
            return controllers->types[t].description;
        }
    }
    return nullptr;
}

unsigned libretro_input_port_device(const LibretroInputInfo* info, unsigned port, unsigned device)
{
    if (device == RETRO_DEVICE_NONE || port >= info->port_count ||
        libretro_input_controller_name(info, port, device) != nullptr)
    {
        return device;
    }
    const LibretroPortControllers* controllers = &info->ports[port];
    for (uint32_t t = 0; t < controllers->count; t++)
    {
        if (controllers->types[t].id != RETRO_DEVICE_NONE)
        {
            return controllers->types[t].id;
        }
    }
    return device;
}

const char* libretro_input_port_name(const LibretroInputInfo* info, unsigned port, unsigned device)
{
    const char* name = libretro_input_controller_name(info, port, device);
    if (name != nullptr)
    {
        return name;
    }
    for (uint32_t d = 0; d < info->descriptor_count; d++)
    {
        const LibretroInputDescriptor* descriptor = &info->descriptors[d];
        if (descriptor->port == port && (descriptor->device & RETRO_DEVICE_MASK) == RETRO_DEVICE_ANALOG &&
            descriptor->index != RETRO_DEVICE_INDEX_ANALOG_BUTTON)
        {
            return "RETROPAD + ANALOG";
        }
    }
    return "RETROPAD";
}

// --- The frontend's input, as a core asks for it ---------------------------

static int16_t joypad_state(const LibretroInputState* input, unsigned port, unsigned id)
{
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK)
    {
        // All 16 buttons at once (we answered yes to GET_INPUT_BITMASKS).
        // int16_t holds 16 bits; the core reads them back as a bitmask.
        return static_cast<int16_t>(input->joypad_buttons[port]);
    }
    if (id < 16)
    {
        return (input->joypad_buttons[port] & (1u << id)) != 0 ? 1 : 0;
    }
    return 0;
}

static int16_t analog_state(const LibretroInputState* input, unsigned port, unsigned index, unsigned id)
{
    if ((index == RETRO_DEVICE_INDEX_ANALOG_LEFT || index == RETRO_DEVICE_INDEX_ANALOG_RIGHT) &&
        (id == RETRO_DEVICE_ID_ANALOG_X || id == RETRO_DEVICE_ID_ANALOG_Y))
    {
        return input->analog[port][index][id];
    }
    if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON && id < 16)
    {
        // Analog buttons: we only have digital ones, so it's fully pressed or not.
        return (input->joypad_buttons[port] & (1u << id)) != 0 ? 0x7fff : 0;
    }
    return 0;
}

static bool cursor_button(const LibretroCursorState* cursor, LibretroCursorButton button)
{
    return (cursor->buttons & (1u << static_cast<unsigned>(button))) != 0;
}

// The pointer: one touch, the cursor's (pressed with its left button).
static int16_t pointer_state(const LibretroInputState* input, unsigned port, unsigned index, unsigned id)
{
    const LibretroCursorState* cursor = &input->cursor[port];
    bool pressed = cursor_button(cursor, LibretroCursorButton::left) && !cursor->off_screen;
    if (id == RETRO_DEVICE_ID_POINTER_COUNT)
    {
        return pressed ? 1 : 0;
    }
    if (index != 0)
    {
        return 0;
    }
    switch (id)
    {
        case RETRO_DEVICE_ID_POINTER_X:          return cursor->off_screen ? -0x8000 : cursor->x;
        case RETRO_DEVICE_ID_POINTER_Y:          return cursor->off_screen ? -0x8000 : cursor->y;
        case RETRO_DEVICE_ID_POINTER_PRESSED:    return pressed ? 1 : 0;
        case RETRO_DEVICE_ID_POINTER_IS_OFFSCREEN: return cursor->off_screen ? 1 : 0;
        default:                                 return 0;
    }
}

static int16_t mouse_state(const LibretroInputState* input, unsigned port, unsigned id)
{
    const LibretroCursorState* cursor = &input->cursor[port];
    switch (id)
    {
        case RETRO_DEVICE_ID_MOUSE_X:         return cursor->mouse_dx;
        case RETRO_DEVICE_ID_MOUSE_Y:         return cursor->mouse_dy;
        case RETRO_DEVICE_ID_MOUSE_LEFT:      return cursor_button(cursor, LibretroCursorButton::left) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_RIGHT:     return cursor_button(cursor, LibretroCursorButton::right) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_MIDDLE:    return cursor_button(cursor, LibretroCursorButton::middle) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_WHEELUP:   return cursor_button(cursor, LibretroCursorButton::wheel_up) ? 1 : 0;
        case RETRO_DEVICE_ID_MOUSE_WHEELDOWN: return cursor_button(cursor, LibretroCursorButton::wheel_down) ? 1 : 0;
        default:                              return 0;
    }
}

// The lightgun: the cursor on the screen, its trigger, reload (aimed off the
// screen while reloading) and other buttons; its d-pad from the RetroPad.
static int16_t lightgun_state(const LibretroInputState* input, unsigned port, unsigned id)
{
    const LibretroCursorState* cursor = &input->cursor[port];
    bool reload = cursor_button(cursor, LibretroCursorButton::reload);
    bool off = cursor->off_screen || reload;
    uint16_t pad = input->joypad_buttons[port];
    switch (id)
    {
        case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X:     return off ? -0x8000 : cursor->x;
        case RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y:     return off ? -0x8000 : cursor->y;
        case RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN: return off ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_TRIGGER:      return cursor_button(cursor, LibretroCursorButton::left) || reload ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_RELOAD:       return reload ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_A:        return cursor_button(cursor, LibretroCursorButton::gun_aux_a) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_B:        return cursor_button(cursor, LibretroCursorButton::gun_aux_b) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_AUX_C:        return cursor_button(cursor, LibretroCursorButton::gun_aux_c) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_START:        return cursor_button(cursor, LibretroCursorButton::gun_start) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_SELECT:       return cursor_button(cursor, LibretroCursorButton::gun_select) ? 1 : 0;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_UP:      return (pad >> RETRO_DEVICE_ID_JOYPAD_UP) & 1;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_DOWN:    return (pad >> RETRO_DEVICE_ID_JOYPAD_DOWN) & 1;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_LEFT:    return (pad >> RETRO_DEVICE_ID_JOYPAD_LEFT) & 1;
        case RETRO_DEVICE_ID_LIGHTGUN_DPAD_RIGHT:   return (pad >> RETRO_DEVICE_ID_JOYPAD_RIGHT) & 1;
        default:                                    return 0;   // the old relative X / Y: unused by current cores
    }
}

int16_t libretro_input_read(const LibretroInputState* input, unsigned port, unsigned device, unsigned index, unsigned id)
{
    // Cores may ask for subclassed devices (e.g. a specific pad type); the low bits are the base device.
    switch (device & RETRO_DEVICE_MASK)
    {
        case RETRO_DEVICE_JOYPAD:  return joypad_state(input, port, id);
        case RETRO_DEVICE_ANALOG:  return analog_state(input, port, index, id);
        case RETRO_DEVICE_POINTER: return pointer_state(input, port, index, id);
        case RETRO_DEVICE_MOUSE:    return mouse_state(input, port, id);
        case RETRO_DEVICE_LIGHTGUN: return lightgun_state(input, port, id);
        // One keyboard for every port, like other frontends.
        case RETRO_DEVICE_KEYBOARD: return id < LIBRETRO_KEY_COUNT ? static_cast<int16_t>(input->keys[id]) : 0;
        default:                   return 0;
    }
}

// ---------------------------------------------------------------------------
// Port adapters
// ---------------------------------------------------------------------------

static void copy_types(LibretroPortControllers* out, const retro_controller_description* types, unsigned count)
{
    *out = LibretroPortControllers{};
    if (types == nullptr)
    {
        return;
    }
    for (unsigned t = 0; t < count && out->count < LIBRETRO_CONTROLLER_TYPES_MAX; t++)
    {
        out->types[out->count].id = types[t].id;
        copy_text(out->types[out->count].description, types[t].desc);
        out->count++;
    }
}

bool libretro_ports_store(LibretroPortLayout* layout, const retro_ext_port_adapters* description, char* error,
                          size_t error_size)
{
    if (description->set_adapters == nullptr)
    {
        std::snprintf(error, error_size, "no set_adapters callback");
        return false;
    }
    if (description->ports == nullptr || description->num_ports == 0 ||
        description->num_ports > LIBRETRO_PHYSICAL_PORTS_MAX)
    {
        std::snprintf(error, error_size, "%u physical ports (1..%u)", description->num_ports, LIBRETRO_PHYSICAL_PORTS_MAX);
        return false;
    }
    for (unsigned p = 0; p < description->num_ports; p++)
    {
        const retro_ext_physical_port* port = &description->ports[p];
        if (port->num_adapters > LIBRETRO_ADAPTERS_MAX || (port->num_adapters > 0 && port->adapters == nullptr))
        {
            std::snprintf(error, error_size, "port %u: %u adapters (at most %u)", p + 1, port->num_adapters,
                          LIBRETRO_ADAPTERS_MAX);
            return false;
        }
        for (unsigned a = 0; a < port->num_adapters; a++)
        {
            const retro_ext_adapter* adapter = &port->adapters[a];
            if (adapter->id == 0 || adapter->id == LIBRETRO_ADAPTER_AUTO || adapter->sub_ports < 1 ||
                adapter->sub_ports > LIBRETRO_MAX_PORTS)
            {
                std::snprintf(error, error_size, "port %u: adapter %u has id %u and %u sub-ports", p + 1, a + 1,
                              adapter->id, adapter->sub_ports);
                return false;
            }
        }
    }

    // Keeps what the frontend wants: the core may describe its ports again.
    unsigned wanted[LIBRETRO_PHYSICAL_PORTS_MAX] = {};
    std::memcpy(wanted, layout->wanted, sizeof(wanted));
    uint32_t serial = layout->serial;
    *layout = LibretroPortLayout{};
    std::memcpy(layout->wanted, wanted, sizeof(wanted));
    layout->serial = serial;

    layout->offered = true;
    layout->port_count = description->num_ports;
    layout->set_adapters = description->set_adapters;
    for (unsigned p = 0; p < description->num_ports; p++)
    {
        const retro_ext_physical_port* in = &description->ports[p];
        LibretroPhysicalPort* out = &layout->ports[p];
        copy_text(out->description, in->desc);
        copy_types(&out->types, in->types, in->num_types);
        for (unsigned a = 0; a < in->num_adapters; a++)
        {
            const retro_ext_adapter* adapter = &in->adapters[a];
            LibretroAdapter* kept = &out->adapters[out->adapter_count];
            kept->id = adapter->id;
            copy_text(kept->description, adapter->desc);
            kept->sub_ports = adapter->sub_ports;
            kept->takes_next_port = (adapter->flags & RETRO_EXT_ADAPTER_TAKES_NEXT_PORT) != 0;
            copy_types(&kept->types, adapter->types, adapter->num_types);
            out->adapter_count++;
        }
    }
    libretro_ports_resolve(layout);
    return true;
}

const LibretroAdapter* libretro_ports_adapter(const LibretroPortLayout* layout, uint32_t physical, unsigned id)
{
    if (physical >= layout->port_count || id == 0)
    {
        return nullptr;
    }
    const LibretroPhysicalPort* port = &layout->ports[physical];
    for (uint32_t a = 0; a < port->adapter_count; a++)
    {
        if (port->adapters[a].id == id)
        {
            return &port->adapters[a];
        }
    }
    return nullptr;
}

void libretro_ports_resolve(LibretroPortLayout* layout)
{
    uint32_t players = 0;
    bool taken = false;   // the adapter on the port before took this one
    for (uint32_t p = 0; p < layout->port_count; p++)
    {
        if (taken)
        {
            layout->applied[p] = 0;
            layout->first_port[p] = RETRO_EXT_PORT_UNUSED;
            taken = false;
            continue;
        }
        unsigned id = layout->wanted[p] == LIBRETRO_ADAPTER_AUTO ? layout->suggested[p] : layout->wanted[p];
        const LibretroAdapter* adapter = libretro_ports_adapter(layout, p, id);
        if (adapter != nullptr && adapter->takes_next_port && p + 1 >= layout->port_count)
        {
            adapter = nullptr;   // a two-port adapter needs a next port
        }
        // The ports after this one still need a player each.
        uint32_t later = layout->port_count - p - 1 - (adapter != nullptr && adapter->takes_next_port ? 1u : 0u);
        if (adapter != nullptr && players + adapter->sub_ports + later > LIBRETRO_MAX_PORTS)
        {
            adapter = nullptr;   // past the most players: not connected
        }
        layout->applied[p] = adapter != nullptr ? adapter->id : 0;
        layout->first_port[p] = players;
        players += adapter != nullptr ? adapter->sub_ports : 1;
        taken = adapter != nullptr && adapter->takes_next_port;
    }
    layout->player_count = players;
}

bool libretro_ports_player(const LibretroPortLayout* layout, uint32_t player, uint32_t* physical, uint32_t* sub_port)
{
    if (player >= layout->player_count)
    {
        return false;
    }
    for (uint32_t p = 0; p < layout->port_count; p++)
    {
        uint32_t first = layout->first_port[p];
        if (first == RETRO_EXT_PORT_UNUSED)
        {
            continue;
        }
        const LibretroAdapter* adapter = libretro_ports_adapter(layout, p, layout->applied[p]);
        uint32_t count = adapter != nullptr ? adapter->sub_ports : 1;
        if (player >= first && player < first + count)
        {
            *physical = p;
            *sub_port = player - first;
            return true;
        }
    }
    return false;
}

const LibretroPortControllers* libretro_ports_player_types(const LibretroPortLayout* layout, uint32_t player)
{
    uint32_t physical = 0;
    uint32_t sub_port = 0;
    if (!libretro_ports_player(layout, player, &physical, &sub_port))
    {
        return nullptr;
    }
    const LibretroAdapter* adapter = libretro_ports_adapter(layout, physical, layout->applied[physical]);
    return adapter != nullptr ? &adapter->types : &layout->ports[physical].types;
}
