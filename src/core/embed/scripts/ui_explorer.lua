
local state = ...
if type(state) ~= "table" then state = { ids = {}, next_id = 1 } end
if type(state.ids) ~= "table" then state.ids = {} end
if type(state.next_id) ~= "number" then state.next_id = 1 end
local ids = state.ids
local function get_instance_id(inst)
    local id = ids[inst]
    if id == nil then
        id = state.next_id
        state.next_id = id + 1
        ids[inst] = id
    end
    return id
end
local MAX_RAW = 40000
local MAX_NODES = 25000
local raw, seen = {}, {}
local truncated = false
local function add_raw(inst)
    if inst == nil then return end
    local ok, is_inst = pcall(function() return typeof(inst) == "Instance" end)
    if not ok or not is_inst then return end
    if seen[inst] then return end
    if #raw >= MAX_RAW then truncated = true; return end
    seen[inst] = true
    raw[#raw + 1] = inst
end

add_raw(game)
local got_instances = false
pcall(function()
    if getinstances then
        local arr = getinstances()
        if arr then
            got_instances = true
            for _, inst in ipairs(arr) do add_raw(inst) end
        end
    end
end)
pcall(function()
    if getnilinstances then
        local arr = getnilinstances()
        if arr then for _, inst in ipairs(arr) do add_raw(inst) end end
    end
end)

local service_names = {
    "Workspace", "Players", "Lighting", "ReplicatedFirst", "ReplicatedStorage",
    "ServerScriptService", "ServerStorage", "StarterGui", "StarterPack", "StarterPlayer",
    "Teams", "SoundService", "Chat", "TextChatService", "LocalizationService",
    "PolicyService", "TestService", "MaterialService", "NetworkClient", "VirtualInputManager",
    "GuiService", "RunService", "UserInputService", "ContextActionService", "ContentProvider",
    "TeleportService", "HttpService", "MarketplaceService", "GroupService", "CollectionService",
    "PathfindingService", "TweenService", "Debris", "LogService", "Stats", "VRService",
    "HapticService", "BadgeService", "SocialService", "ExperienceService", "TextService",
    "ProximityPromptService", "InsertService", "VoiceChatService", "CaptureService",
    "ScriptContext", "ScriptProfilerService", "MicroProfilerService", "StudioService",
    "AccountService", "MessageBusService", "OpenCloudService", "HttpRbxApiService",
    "AvatarEditorService", "LinkingService", "FileManagerService", "BrowserService",
    "NotificationService", "AdService", "AssetService", "CookiesService", "DataStoreService",
    "JointsService", "KeyframeSequenceProvider", "Selection", "TimerService",
    "TouchInputService", "OmniRecommendationsService", "AppUpdateService", "UGCValidationService"
}
local service_roots = {}
for _, name in ipairs(service_names) do
    pcall(function()
        local service = game:GetService(name)
        if service then
            service_roots[#service_roots + 1] = service
            add_raw(service)
        end
    end)
end

pcall(function()
    local players = game:GetService("Players")
    add_raw(players)
    add_raw(players.LocalPlayer)
    for _, plr in ipairs(players:GetPlayers()) do
        add_raw(plr)
        for _, d in ipairs(plr:GetDescendants()) do add_raw(d) end
    end
end)

-- getinstances() only knows instances the executor has already handed out as
-- userdata, so walk the real service trees as well; add_raw dedups by instance.
for _, root in ipairs(service_roots) do
    if #raw < MAX_RAW then
        pcall(function()
            for _, d in ipairs(root:GetDescendants()) do add_raw(d) end
        end)
    end
end

if not got_instances then
    pcall(function()
        for _, inst in ipairs(game:GetDescendants()) do add_raw(inst) end
    end)
end

local nodes = {}
local by_inst = {}
local function ensure_node(inst)
    local idx = by_inst[inst]
    if idx then return idx end
    if #nodes >= MAX_NODES then truncated = true; return nil end
    local name, cls = "Instance", "Instance"
    pcall(function() name = tostring(inst.Name) end)
    pcall(function() cls = tostring(inst.ClassName) end)
    idx = #nodes + 1
    by_inst[inst] = idx
    nodes[idx] = {name = name, cls = cls, parent = 0, inst = inst, id = get_instance_id(inst)}
    return idx
end

local root_idx = ensure_node(game)
for i = 1, #raw do
    local inst = raw[i]
    local idx = ensure_node(inst)
    if idx then
        local cur_inst = inst
        local cur_idx = idx
        local depth = 0
        while depth < 64 do
            local ok, parent = pcall(function() return cur_inst.Parent end)
            if not ok or parent == nil then break end
            local pidx = by_inst[parent]
            if not pidx then pidx = ensure_node(parent) end
            if not pidx then break end
            nodes[cur_idx].parent = pidx
            if pidx == cur_idx then nodes[cur_idx].parent = 0; break end
            cur_inst = parent
            cur_idx = pidx
            depth = depth + 1
        end
    end
end

local children = {}
for i = 1, #nodes do children[i] = {} end
for i = 1, #nodes do
    if i ~= root_idx then
        local p = nodes[i].parent
        if p > 0 and p ~= i and children[p] then
            children[p][#children[p] + 1] = i
        end
    end
end
local root_service_order = {
    "Workspace", "Players", "Lighting", "MaterialService", "NetworkClient",
    "ReplicatedFirst", "ReplicatedStorage", "ServerScriptService", "ServerStorage",
    "StarterGui", "StarterPack", "StarterPlayer", "Teams", "SoundService", "Chat",
    "TextChatService", "LocalizationService"
}
local service_priority = {}
for i, name in ipairs(root_service_order) do
    service_priority[name] = i
end
local next_priority = #root_service_order + 1
for _, name in ipairs(service_names) do
    if not service_priority[name] then
        service_priority[name] = next_priority
        next_priority = next_priority + 1
    end
end

for i = 1, #nodes do
    local is_root = (i == root_idx)
    table.sort(children[i], function(a, b)
        if is_root then
            local pa, pb = service_priority[nodes[a].name], service_priority[nodes[b].name]
            if pa and pb then
                if pa ~= pb then return pa < pb end
            elseif pa then
                return true
            elseif pb then
                return false
            end
        end
        local an, bn = string.lower(nodes[a].name), string.lower(nodes[b].name)
        if an == bn then
            local ac, bc = string.lower(nodes[a].cls), string.lower(nodes[b].cls)
            if ac == bc then return a < b end
            return ac < bc
        end
        return an < bn
    end)
end

local out = {}
local count = 0
local function emit(idx, parent_out)
    if count >= MAX_NODES then truncated = true; return end
    local n = nodes[idx]
    count = count + 1
    local my = count
    out[my] = {n.name, n.cls, parent_out, n.inst, n.id}
    local kids = children[idx]
    for j = 1, #kids do
        if count >= MAX_NODES then truncated = true; break end
        emit(kids[j], my)
    end
end
emit(root_idx, 0)
return out, truncated
