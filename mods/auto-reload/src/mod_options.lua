-- HD2-Addon: mods/local/auto_reload_c_options
local dll_name, mod_id = "auto_reload.dll", "local.auto-reload-c"
local mod_english, mod_chinese = "Auto Reload", "自动换弹"
local options = {
    {"auto_reload_c.enabled", "Enable auto reload", "启用自动换弹"},
    {"auto_reload_c.block_fire", "Block firing while reloading", "换弹时禁止开火"},
}

local ffi = require('ffi')
ffi.cdef[[
void *GetModuleHandleA(const char *name);
void *GetProcAddress(void *module, const char *name);
]]

local function localized(english, chinese)
    return function()
        local registry = rawget(_G, 'BingusTranslations')
        local language = type(registry) == 'table' and (registry.override or registry.game_language or registry.steam_language)
        return type(language) == 'string' and language:sub(1, 2) == 'zh' and chinese or english
    end
end

local provider, get, set
local registered, attached = {}, {}

local function install()
    local menu = rawget(_G, 'ModOptionsMenu')
    if type(menu) ~= 'table' or menu.api ~= 1 or type(menu.register_option) ~= 'function' or
        type(menu.get) ~= 'function' or type(menu.on_change) ~= 'function' then return end

    if not get then
        local module = ffi.C.GetModuleHandleA(dll_name)
        if module == nil then return end
        local read = ffi.C.GetProcAddress(module, 'hellforge_menu_get_v1')
        local write = ffi.C.GetProcAddress(module, 'hellforge_menu_set_v1')
        if read == nil or write == nil then return end
        get = ffi.cast('int (*)(unsigned int)', read)
        set = ffi.cast('int (*)(unsigned int, int)', write)
    end

    if provider ~= menu then provider, registered, attached = menu, {}, {} end
    for i, option in ipairs(options) do
        local index = i - 1
        local id = option[1]
        if not registered[i] then
            local initial = get(index)
            if initial >= 0 then
                registered[i] = menu.register_option(id, {
                    type = 'toggle', default = initial ~= 0, mod_id = mod_id,
                    mod = localized(mod_english, mod_chinese), label = localized(option[2], option[3]),
                })
            end
        end
        if registered[i] and not attached[i] then
            local saved = menu.get(id)
            if type(saved) == 'boolean' then set(index, saved and 1 or 0) end
            attached[i] = menu.on_change(id, function(value)
                if type(value) == 'boolean' then set(index, value and 1 or 0) end
            end)
        end
    end
end

local reported
local function poll()
    local ok, reason = pcall(install)
    if ok then
        reported = nil
    elseif reason ~= reported then
        reported = reason
        print('[' .. mod_id .. '] MODS settings: ' .. tostring(reason))
    end
end

local previous_update = update
local frames = 0
poll()
update = function(...)
    frames = frames + 1
    if frames == 30 then
        frames = 0
        poll()
    end
    if previous_update then return previous_update(...) end
end
