// A core's options, whichever of the three APIs it declares them with (v0, v1, v2): one
// list for all, the values carried over or taken from the saved ones, and the lookups
// and changes on that list.

#include "libretro_options.h"

#include <cstring>

#include "host_log.h"

static std::string text_or_empty(const char* text)
{
    return text != nullptr ? std::string(text) : std::string();
}

void libretro_options_free(LibretroOptions* options)
{
    *options = LibretroOptions{};
}

// ---------------------------------------------------------------------------
// One format for all three APIs
// ---------------------------------------------------------------------------

// What every API boils down to, still pointing at the core's (or our scratch)
// memory: a text may be nullptr.
struct OptionSource
{
    const char*                   key               = nullptr;
    const char*                   label             = nullptr;
    const char*                   label_in_category = nullptr;
    const char*                   info              = nullptr;
    const char*                   category_key      = nullptr;
    const retro_core_option_value* values           = nullptr;   // up to RETRO_NUM_CORE_OPTION_VALUES_MAX, ends at value == nullptr
    const char*                   default_value     = nullptr;
};

static uint32_t count_values(const retro_core_option_value* values)
{
    uint32_t count = 0;
    while (count < RETRO_NUM_CORE_OPTION_VALUES_MAX && values[count].value != nullptr)
    {
        count++;
    }
    return count;
}

// The index of `value` in the option's values, or -1 (also for nullptr).
static int32_t value_index(const LibretroOption* option, const char* value)
{
    for (size_t i = 0; value != nullptr && i < option->values.size(); i++)
    {
        if (option->values[i] == value)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

// Copies one source into `option`. Returns false on a bad definition (logged).
static bool build_option(LibretroOption* option, const OptionSource* source)
{
    uint32_t value_count = count_values(source->values);
    if (value_count == 0)
    {
        host_log(LogLevel::warning, "Core option %s has no values; ignored", source->key);
        return false;
    }

    option->key               = source->key;
    option->label             = source->label != nullptr ? source->label : source->key;
    option->label_in_category = text_or_empty(source->label_in_category);
    option->info              = text_or_empty(source->info);
    option->category_key      = text_or_empty(source->category_key);
    option->values.reserve(value_count);
    option->value_labels.reserve(value_count);
    for (uint32_t i = 0; i < value_count; i++)
    {
        option->values.push_back(source->values[i].value);
        option->value_labels.push_back(text_or_empty(source->values[i].label));
    }

    // A default that isn't one of the values: use the first, like other frontends do.
    int32_t default_index = value_index(option, source->default_value);
    if (default_index < 0 && source->default_value != nullptr)
    {
        host_log(LogLevel::warning, "Core option %s: default '%s' is not one of its values; using '%s'",
                 option->key.c_str(), source->default_value, option->values[0].c_str());
    }
    option->default_index = default_index >= 0 ? static_cast<uint32_t>(default_index) : 0;
    option->current_index = option->default_index;
    option->visible = true;
    return true;
}

// An option declared again keeps its current value (if that value is still one
// of its values) and its visibility. Returns false for a new option.
static bool carry_over_value(LibretroOption* option, const LibretroOptions* previous)
{
    const LibretroOption* old_option = libretro_options_find(previous, option->key.c_str());
    if (old_option == nullptr)
    {
        return false;
    }
    int32_t index = value_index(option, old_option->values[old_option->current_index].c_str());
    if (index >= 0)
    {
        option->current_index = static_cast<uint32_t>(index);
    }
    option->visible = old_option->visible;
    return true;
}

// A new option takes the frontend's saved value, when there is a valid one.
static void apply_saved_value(LibretroOption* option, const LibretroOptions* options)
{
    for (size_t i = 0; i < options->saved.size(); i++)
    {
        const LibretroSavedOption* saved = &options->saved[i];
        if (saved->key != option->key)
        {
            continue;
        }
        int32_t index = value_index(option, saved->value.c_str());
        if (index >= 0)
        {
            option->current_index = static_cast<uint32_t>(index);
            return;
        }
        host_log(LogLevel::warning, "Saved value \"%s\" for core option %s is not one of its values; using the default",
                 saved->value.c_str(), option->key.c_str());
        return;
    }
}

void libretro_options_set_saved(LibretroOptions* options, const LibretroOptionValue* values, uint32_t count)
{
    options->saved.clear();
    for (uint32_t i = 0; i < count; i++)
    {
        LibretroSavedOption saved;
        saved.key = text_or_empty(values[i].key);
        saved.value = text_or_empty(values[i].value);
        options->saved.push_back(saved);
    }
}

// Builds a complete new list from `sources`, then swaps it in.
static void install(LibretroOptions* options, const std::vector<OptionSource>* sources,
                    const retro_core_option_v2_category* categories, uint32_t api)
{
    // Bad definitions are skipped (logged), not fatal: the rest still works.
    std::vector<LibretroOption> list;
    list.reserve(sources->size());
    for (size_t i = 0; i < sources->size(); i++)
    {
        const OptionSource* source = &(*sources)[i];
        bool duplicate = false;
        for (size_t j = 0; j < list.size() && !duplicate; j++)
        {
            duplicate = list[j].key == source->key;
        }
        if (duplicate)
        {
            host_log(LogLevel::warning, "Core option %s is defined twice; the second one is ignored", source->key);
            continue;
        }
        list.push_back(LibretroOption{});
        LibretroOption* option = &list.back();
        if (!build_option(option, source))
        {
            list.pop_back();
            continue;
        }
        if (!carry_over_value(option, options))
        {
            apply_saved_value(option, options);
        }
    }

    std::vector<LibretroOptionCategory> category_list;
    for (uint32_t i = 0; categories != nullptr && categories[i].key != nullptr; i++)
    {
        LibretroOptionCategory category;
        category.key = categories[i].key;
        category.label = categories[i].desc != nullptr ? categories[i].desc : categories[i].key;
        category.info = text_or_empty(categories[i].info);
        category_list.push_back(category);
    }

    // Swap in. The core will read values on its own; a fresh list isn't an "update".
    options->options.swap(list);
    options->categories.swap(category_list);
    options->api_used = api;
    options->serial++;
}

// ---------------------------------------------------------------------------
// v2 and v1: already structured
// ---------------------------------------------------------------------------

void libretro_options_register_v2(LibretroOptions* options, const retro_core_options_v2* definitions)
{
    std::vector<OptionSource> sources;
    for (uint32_t i = 0; definitions->definitions != nullptr && definitions->definitions[i].key != nullptr; i++)
    {
        const retro_core_option_v2_definition* definition = &definitions->definitions[i];
        OptionSource source = {};
        source.key               = definition->key;
        source.label             = definition->desc;
        source.label_in_category = definition->desc_categorized;
        source.info              = definition->info;   // info_categorized not used yet
        source.category_key      = definition->category_key;
        source.values            = definition->values;
        source.default_value     = definition->default_value;
        sources.push_back(source);
    }
    install(options, &sources, definitions->categories, 2);
}

void libretro_options_register_v1(LibretroOptions* options, const retro_core_option_definition* definitions)
{
    std::vector<OptionSource> sources;
    for (uint32_t i = 0; definitions[i].key != nullptr; i++)
    {
        OptionSource source = {};
        source.key           = definitions[i].key;
        source.label         = definitions[i].desc;
        source.info          = definitions[i].info;
        source.values        = definitions[i].values;
        source.default_value = definitions[i].default_value;
        sources.push_back(source);
    }
    install(options, &sources, nullptr, 1);
}

// ---------------------------------------------------------------------------
// v0: "Label; first|second|third"
// ---------------------------------------------------------------------------

void libretro_options_register_v0(LibretroOptions* options, const retro_variable* variables)
{
    size_t count = 0;
    while (variables[count].key != nullptr)
    {
        count++;
    }

    // Scratch: a writable copy of each "value" string (split in place) and a
    // value array per variable pointing into it. Both sized once, so the
    // pointers stay good; install() copies everything.
    std::vector<OptionSource> sources;
    std::vector<std::string> texts(count);
    std::vector<retro_core_option_value> value_arrays(count * RETRO_NUM_CORE_OPTION_VALUES_MAX);

    for (size_t i = 0; i < count; i++)
    {
        const char* key = variables[i].key;
        const char* text = variables[i].value;
        const char* separator = text != nullptr ? std::strstr(text, "; ") : nullptr;
        if (separator == nullptr)
        {
            host_log(LogLevel::warning, "Core option %s: '%s' is not 'Label; value|value'; ignored", key,
                     text != nullptr ? text : "(null)");
            continue;
        }

        texts[i] = text;
        char* label = texts[i].data();
        char* list = label + (separator - text);
        *list = '\0';      // ends the label at ';'
        list += 2;         // skips "; "

        retro_core_option_value* values = &value_arrays[i * RETRO_NUM_CORE_OPTION_VALUES_MAX];
        uint32_t value_count = 0;
        char* cursor = list;
        while (*cursor != '\0' && value_count < RETRO_NUM_CORE_OPTION_VALUES_MAX - 1)
        {
            char* bar = std::strchr(cursor, '|');
            if (bar != nullptr)
            {
                *bar = '\0';
            }
            if (*cursor != '\0')
            {
                values[value_count].value = cursor;
                value_count++;
            }
            if (bar == nullptr)
            {
                break;
            }
            cursor = bar + 1;
        }

        OptionSource source = {};
        source.key           = key;
        source.label         = label;
        source.values        = values;
        source.default_value = value_count > 0 ? values[0].value : nullptr;   // v0: first = default
        sources.push_back(source);
    }
    install(options, &sources, nullptr, 0);
}

// ---------------------------------------------------------------------------
// Lookups and changes
// ---------------------------------------------------------------------------

// The index of the option called `key`, or -1 (also for nullptr).
static int32_t option_index(const LibretroOptions* options, const char* key)
{
    for (size_t i = 0; key != nullptr && i < options->options.size(); i++)
    {
        if (options->options[i].key == key)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

const LibretroOption* libretro_options_find(const LibretroOptions* options, const char* key)
{
    int32_t index = option_index(options, key);
    return index >= 0 ? &options->options[static_cast<size_t>(index)] : nullptr;
}

const char* libretro_options_get(const LibretroOptions* options, const char* key)
{
    const LibretroOption* option = libretro_options_find(options, key);
    return option != nullptr ? option->values[option->current_index].c_str() : nullptr;
}

bool libretro_options_set(LibretroOptions* options, const char* key, const char* value)
{
    int32_t index = option_index(options, key);
    if (index < 0)
    {
        host_log(LogLevel::warning, "Option %s: no such option", key != nullptr ? key : "(null)");
        return false;
    }
    LibretroOption* option = &options->options[static_cast<size_t>(index)];
    int32_t chosen = value_index(option, value);
    if (chosen < 0)
    {
        host_log(LogLevel::warning, "Option %s: '%s' is not one of its values", option->key.c_str(),
                 value != nullptr ? value : "(null)");
        return false;
    }
    if (option->current_index != static_cast<uint32_t>(chosen))
    {
        option->current_index = static_cast<uint32_t>(chosen);
        options->updated = true;
        host_log(LogLevel::info, "Option %s = %s", option->key.c_str(), option->values[option->current_index].c_str());
    }
    return true;
}

bool libretro_options_set_visible(LibretroOptions* options, const char* key, bool visible)
{
    int32_t index = option_index(options, key);
    if (index < 0)
    {
        return false;
    }
    options->options[static_cast<size_t>(index)].visible = visible;
    return true;
}

bool libretro_options_take_update(LibretroOptions* options)
{
    bool updated = options->updated;
    options->updated = false;
    return updated;
}
