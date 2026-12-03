-- HD2-Addon: mods/local/field_sample_drops_c_options
-- Optional settings adapter for CowboyBingus ModOptionsMenu.
local ffi = require('ffi')
ffi.cdef[[
void *GetModuleHandleA(const char *name);
void *GetProcAddress(void *module, const char *name);
typedef struct {
    const char *id, *label;
    uint32_t slider;
    double current, min, max, step;
} FsdMenuOption;
typedef struct {
    uint32_t size, version, count;
    const char *name, *mod_id;
    int (*read)(uint32_t, FsdMenuOption *);
    int (*change)(uint32_t, double);
} FsdMenuApi;
]]

local bridge
local provider
local rows = {}
local row = ffi.new('FsdMenuOption[1]')
local chinese_labels = {
    enabled = '启用样本掉落',
    drop_radius_m = '最远击杀距离（米）',
    tier_1_enabled = '启用普通样本',
    threshold_1 = '普通样本所需击杀数',
    tier_2_enabled = '启用稀有样本',
    threshold_2 = '稀有样本所需击杀数',
    tier_3_enabled = '启用超级样本',
    threshold_3 = '超级样本所需击杀数',
    scale_by_player_count = '按小队人数调整阈值',
    player_scale_factor = '每增加一名队友的阈值增幅',
    show_ui = '显示样本进度 HUD',
}

local function localized(english, chinese)
    return function()
        local registry = rawget(_G, 'BingusTranslations')
        local language = type(registry) == 'table' and (registry.override or registry.game_language or registry.steam_language)
        return type(language) == 'string' and language:sub(1, 2) == 'zh' and (chinese or english) or english
    end
end

local function find_bridge()
    local module = ffi.C.GetModuleHandleA('field_sample_drops.dll')
    if module == nil then return end
    local export = ffi.C.GetProcAddress(module, 'field_sample_drops_menu_v1')
    if export == nil then return end
    return ffi.cast('const FsdMenuApi *(*)(void)', export)
end

local function push(menu, state, id, value)
    state.syncing = true
    local ok, accepted = pcall(menu.set, id, value)
    state.syncing = false
    if ok and accepted then state.display = value end
    return ok and accepted
end

local function listener(native, index, state, slider)
    return function(value)
        if state.syncing then return end
        if slider and type(value) == 'number' then
            state.display = value
            native.change(index, value)
        elseif not slider and type(value) == 'boolean' then
            state.display = value
            native.change(index, value and 1 or 0)
        end
    end
end

local function sync()
    local menu = rawget(_G, 'ModOptionsMenu')
    if type(menu) ~= 'table' or menu.api ~= 1 or type(menu.register_option) ~= 'function' or
       type(menu.set) ~= 'function' or type(menu.on_change) ~= 'function' then return end

    bridge = bridge or find_bridge()
    local native = bridge and bridge()
    if native == nil or native.version ~= 1 or native.size < ffi.sizeof('FsdMenuApi') then return end
    if provider ~= menu then provider, rows = menu, {} end

    for index = 0, native.count - 1 do
        if native.read(index, row) == 1 then
            local option = row[0]
            local id = ffi.string(option.id)
            local slider = option.slider ~= 0
            local state = rows[index] or {}
            rows[index] = state
            if not state.registered then
                local spec = {
                    type = slider and 'slider' or 'toggle',
                    label = localized(ffi.string(option.label), chinese_labels[id:match('%.([^%.]+)$')]),
                    mod = localized(ffi.string(native.name), '样本掉落'),
                    mod_id = ffi.string(native.mod_id),
                }
                if slider then
                    spec.default = option.current
                    spec.min, spec.max, spec.step = option.min, option.max, option.step
                else
                    spec.default = option.current ~= 0
                end
                state.registered = menu.register_option(id, spec)
                state.max = option.max
            end
            if state.registered then
                local value
                if slider then value = math.min(option.current, state.max)
                else value = option.current ~= 0 end
                if state.display == value or push(menu, state, id, value) then
                    if not state.ready then
                        state.ready = menu.on_change(id, listener(native, index, state, slider))
                    end
                end
            end
        end
    end
end

-- Discovery can precede both the provider and the DLL. Keep the normal
-- update chain intact and refresh at intervals to reconcile the saved settings.
local previous_update = update
local frames = 0
local function poll()
    local ok, why = pcall(sync)
    if not ok then
        print('[FieldSampleDrops] MODS bridge: ' .. tostring(why))
    end
end
poll()
update = function(...)
    frames = frames + 1
    if frames == 30 then
        frames = 0
        poll()
    end
    if previous_update then return previous_update(...) end
end
