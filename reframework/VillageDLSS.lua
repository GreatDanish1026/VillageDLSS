-- VillageDLSS companion script (REFramework autorun).
-- Sets Resident Evil Village's Image Quality (render scale) to the DLSS mode chosen in the
-- VillageDLSS settings (REFramework menu, VillageDLSS section). The add-on writes the wanted scale (0 = leave the game's slider
-- alone) to reframework/data/VillageDLSS_mode.txt; this script applies it through
-- via.render.RenderConfig.ImageQualityRate, keeps it applied if the menu changes it, and puts the
-- game's own value back when the mode goes back to the slider or DLSS is switched off. It writes
-- "<current value> <frame> <FidelityFX on> <outside writes>" to reframework/data/VillageDLSS_status.txt
-- for the overlay.
--
-- The value is held every frame, just before the game renders (BeginRendering): anything else that
-- sets ImageQualityRate (the game applying its options, another script) never reaches a rendered
-- frame. Putting it back only every 30 frames let the two values take turns: the render size, and
-- with it the DLSS feature, flipped between them with bad frame pacing (issue #4). A value found
-- that way is remembered as the game's, for when the mode goes back to the slider.
-- (set_ImageQualityRate itself can't be hooked: REFramework fails to hook it.)
--
-- The game's FidelityFX Super Resolution option (RT build) sets the render size itself while it's
-- on, whatever ImageQualityRate says, and RenderConfig's set_UpscaleType can't be called from here
-- (it throws): the add-on can only point at the option.

local rc_type = sdk.find_type_definition("via.render.RenderConfig")
local original = nil  -- the game's value before the first override
local frame = 0
local holding = 0     -- the value being held (0: none)
local outside = 0     -- frames where something else had set another value

local function get_rate(rc)
    return sdk.call_native_func(rc, rc_type, "get_ImageQualityRate")
end

local function set_rate(rc, v)
    sdk.call_native_func(rc, rc_type, "set_ImageQualityRate", v)
end

local function hold()
    if holding <= 0 or not rc_type then return end
    pcall(function()
        local rc = sdk.get_native_singleton("via.render.RenderConfig")
        if not rc then return end
        local cur = get_rate(rc)
        if math.abs(cur - holding) > 0.001 then
            outside = outside + 1
            if original ~= nil then original = cur end
            set_rate(rc, holding)
        end
    end)
end

local held_before_rendering = pcall(re.on_pre_application_entry, "BeginRendering", hold)

local function fidelityfx_on()
    local om = sdk.get_managed_singleton("app.ropeway.OptionManager")
    if not om then return -1 end
    local ok, on = pcall(function() return om:call("get_IsFidelityFXSuperResolutionOn") end)
    if not ok or on == nil then return -1 end
    return on and 1 or 0
end

re.on_frame(function()
    frame = frame + 1
    if not held_before_rendering then hold() end
    if frame % 30 ~= 0 or not rc_type then return end
    local ok, err = pcall(function()
        local rc = sdk.get_native_singleton("via.render.RenderConfig")
        if not rc then return end
        local want = tonumber(fs.read("VillageDLSS_mode.txt") or "") or 0
        local cur = get_rate(rc)
        if want > 0 then
            if original == nil then original = cur end
            holding = want
            if math.abs(cur - want) > 0.001 then
                set_rate(rc, want)
                cur = get_rate(rc)
            end
        else
            holding = 0
            if original ~= nil then
                set_rate(rc, original)
                original = nil
                cur = get_rate(rc)
            end
        end
        fs.write("VillageDLSS_status.txt", string.format("%.4f %d %d %d", cur or -1, frame, fidelityfx_on(), outside))
    end)
    if not ok then fs.write("VillageDLSS_status.txt", "error " .. tostring(err)) end
end)

-- Full-resolution ray traced reflections (the add-on's "Full-resolution reflections" switch).
-- The add-on writes 0 (full resolution) or -1 (leave the game's setting) to
-- reframework/data/VillageDLSS_rt.txt; this sets via.render.ExperimentalRayTrace.SpecularResolution on
-- the main camera (0 = Origin_Res, 1 = Half_Res), keeps it there, and puts the game's value back
-- on -1. The current value goes to reframework/data/VillageDLSS_rt_status.txt.
local rt_typeof = nil
local rt_original = nil
local rt_frame = 0

local function rt_component()
    local cam = sdk.get_primary_camera()
    if not cam then return nil end
    local go = cam:call("get_GameObject")
    if not go then return nil end
    if not rt_typeof then rt_typeof = sdk.typeof("via.render.ExperimentalRayTrace") end
    if not rt_typeof then return nil end
    return go:call("getComponent(System.Type)", rt_typeof)
end

re.on_frame(function()
    rt_frame = rt_frame + 1
    if rt_frame % 30 ~= 15 then return end
    local ok, err = pcall(function()
        local want = tonumber(fs.read("VillageDLSS_rt.txt") or "") or -1
        if want < 0 and rt_original == nil then return end  -- nothing asked, nothing to undo
        local c = rt_component()
        if not c then return end
        local cur = c:call("get_SpecularResolution")
        if want >= 0 then
            if rt_original == nil then rt_original = cur end
            if cur ~= want then c:call("set_SpecularResolution", want) end
        else
            c:call("set_SpecularResolution", rt_original)
            rt_original = nil
        end
        fs.write("VillageDLSS_rt_status.txt", tostring(c:call("get_SpecularResolution")))
    end)
    if not ok then fs.write("VillageDLSS_rt_status.txt", "error " .. tostring(err)) end
end)

-- Path tracing (the add-on's "Path tracing" setting; from MiguelAlonso1's PR #8). The add-on writes 2
-- (path tracing) or -1 (the game's own) to reframework/data/VillageDLSS_lighting.txt and "<bounces>
-- <samples per pixel>" to VillageDLSS_pt.txt; this switches the main camera's
-- via.render.ExperimentalRayTrace to Pure Path Tracing the way REFramework's Graphics > Ray Tracing
-- Tweaks does (which must be off, or it fights this), and puts the game's own values back on -1.
-- Status goes to reframework/data/VillageDLSS_lighting_status.txt.
local lt_frame = 0
local lt_orig = nil        -- { mode =, enabled = } of the component before the first change
local lt_shadow_orig = nil -- DynamicShadowEnable before path tracing turned it off
local lt_pure = nil        -- the Pure Path Tracing enum value
local lt_bounce, lt_spp = "?", "?"
local lt_addr = nil        -- the component the settings below were applied to
local lt_applied = nil     -- "<bounce>/<spp>" applied, nil = apply again

local function lt_pure_value()
    if lt_pure then return lt_pure end
    local td = sdk.find_type_definition("via.render.ExperimentalRayTrace.Raytracing")
    if not td then return nil end
    for _, f in ipairs(td:get_fields()) do
        if f:is_static() then
            local name = f:get_name():lower()
            if name:find("pure") and name:find("path") then lt_pure = f:get_data(nil) end
        end
    end
    return lt_pure
end

local function lt_call_if(obj, name, ...)
    local t = obj:get_type_definition()
    if t and t:get_method(name) then return true, obj:call(name, ...) end
    return false
end

local function lt_renderer_shadows(set)  -- static Renderer.DynamicShadowEnable
    local t = sdk.find_type_definition("via.render.Renderer")
    if not t then return nil end
    local g, s = t:get_method("get_DynamicShadowEnable"), t:get_method("set_DynamicShadowEnable")
    if not g or not s then return nil end
    if set ~= nil then s:call(nil, set) end
    return g:call(nil)
end

-- While path tracing: held every frame just before the game renders, as the render scale is. A game
-- that sets its ray tracing mode or shadow maps back (RE4) otherwise got them back for up to 30
-- frames at a time: the lighting flickered between path traced and not. Counted for the status.
local lt_hold = false
local lt_fights = { mode = 0, enabled = 0, shadows = 0 }
local function lt_hold_frame()
    if not lt_hold or lt_pure == nil then return end
    pcall(function()
        local c = rt_component()
        if not c then return end
        if c:call("get_RaytracingMode") ~= lt_pure then
            lt_fights.mode = lt_fights.mode + 1
            c:call("set_RaytracingMode", lt_pure)
            lt_applied = nil  -- bounces and samples again at the next tick
        end
        local _, en = lt_call_if(c, "get_Enabled")
        if en == false then
            lt_fights.enabled = lt_fights.enabled + 1
            lt_call_if(c, "set_Enabled", true)
        end
        if lt_renderer_shadows(nil) then
            lt_fights.shadows = lt_fights.shadows + 1
            lt_renderer_shadows(false)
        end
    end)
end
local lt_held_before_rendering = pcall(re.on_pre_application_entry, "BeginRendering", lt_hold_frame)

re.on_frame(function()
    lt_frame = lt_frame + 1
    if not lt_held_before_rendering then lt_hold_frame() end
    if lt_frame % 30 ~= 7 then return end
    local ok, err = pcall(function()
        local lt_txt = fs.read("VillageDLSS_lighting.txt")
        if lt_txt == "" then return end  -- the plugin is rewriting the file: next tick
        local want = tonumber(lt_txt or "") or -1
        if want ~= 2 and lt_orig == nil then
            fs.write("VillageDLSS_lighting_status.txt", string.format("mode=-1 idle %d", lt_frame))
            return
        end
        local c = rt_component()
        if not c then return end
        local pure = lt_pure_value()
        if pure == nil then error("Pure Path Tracing not found in this game") end
        local cur_mode = c:call("get_RaytracingMode")
        local _, cur_en = lt_call_if(c, "get_Enabled")
        if lt_orig == nil then lt_orig = { mode = cur_mode, enabled = cur_en } end
        -- Setters only run when something differs: calling them every 30 frames restarts the path
        -- tracer's accumulation (noisier, blurrier reflections) and stalls the frames.
        local addr = c:get_address()
        if addr ~= lt_addr then lt_addr, lt_applied = addr, nil end  -- new camera / component: apply again

        lt_hold = want == 2
        if want == 2 then
            local pt_txt = fs.read("VillageDLSS_pt.txt")
            if pt_txt == "" then return end  -- being rewritten: next tick
            local b, p = (pt_txt or ""):match("(%d+)%s+(%d+)")
            b, p = tonumber(b) or 2, tonumber(p) or 2
            if cur_en == false then lt_call_if(c, "set_Enabled", true) end
            if cur_mode ~= pure then c:call("set_RaytracingMode", pure); lt_applied = nil end
            local key = b .. "/" .. p
            if lt_applied ~= key then
                if not lt_call_if(c, "setBounce", b) then lt_call_if(c, "set_RayBounce", b) end
                lt_call_if(c, "setSpp", p)
                lt_bounce, lt_spp, lt_applied = b, p, key
            end
            -- The path tracer traces its own shadows: the shadow maps would only cost time.
            local s = lt_renderer_shadows(nil)
            if s ~= nil then
                if lt_shadow_orig == nil then lt_shadow_orig = s end
                if s then lt_renderer_shadows(false) end
            end
        else  -- back to the game's own values, once
            if lt_shadow_orig ~= nil then
                lt_renderer_shadows(lt_shadow_orig)
                lt_shadow_orig = nil
            end
            if lt_orig.enabled ~= nil then lt_call_if(c, "set_Enabled", lt_orig.enabled) end
            c:call("set_RaytracingMode", lt_orig.mode)
            lt_orig, lt_applied = nil, nil
        end

        local _, en = lt_call_if(c, "get_Enabled")
        fs.write("VillageDLSS_lighting_status.txt", string.format("mode=%d rt=%s spp=%s bounce=%s shadows=%s enabled=%s %d held back: mode %d enabled %d shadows %d",
            want, tostring(c:call("get_RaytracingMode")), tostring(lt_spp), tostring(lt_bounce),
            tostring(lt_renderer_shadows(nil)), tostring(en), lt_frame, lt_fights.mode, lt_fights.enabled, lt_fights.shadows))
    end)
    if not ok then fs.write("VillageDLSS_lighting_status.txt", "error " .. tostring(err)) end
end)
