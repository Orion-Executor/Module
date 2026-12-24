if rawget(getgenv(), "__orion_remote_spy_watcher") == 1 then
    return
end
getgenv().__orion_remote_spy_watcher = 1
local callbacks_seen = {}
getgenv().__orion_remote_spy_callbacks = callbacks_seen
local function attach_event(inst, signalName, method)
    local ok, sig = pcall(function() return inst[signalName] end)
    if not ok or sig == nil then return end
    pcall(function()
        sig:Connect(function(...)
            __orion_remote_spy_incoming(inst, method, ...)
        end)
    end)
end
local function attach_callback(inst, method)
    local ok, cb = pcall(getcallbackvalue, inst, method)
    if not ok or typeof(cb) ~= "function" then return end
    if callbacks_seen[cb] then return end
    callbacks_seen[cb] = true
    local wrapped = function(...)
        if __orion_remote_spy_incoming(inst, method, ...) then
            return nil
        end
        return cb(...)
    end
    pcall(setcallbackvalue, inst, method, wrapped)
end
local function attach(inst)
    local cls = inst.ClassName
    if cls == "RemoteEvent" or cls == "UnreliableRemoteEvent" then
        attach_event(inst, "OnClientEvent", "OnClientEvent")
    elseif cls == "BindableEvent" then
        attach_event(inst, "Event", "Event")
    elseif cls == "RemoteFunction" then
        attach_callback(inst, "OnClientInvoke")
    elseif cls == "BindableFunction" then
        attach_callback(inst, "OnInvoke")
    end
end
local ok, list = pcall(function() return game:GetDescendants() end)
if ok then
    for _, inst in ipairs(list) do
        if typeof(inst) == "Instance" and (inst.ClassName == "RemoteEvent" or inst.ClassName == "UnreliableRemoteEvent" or
            inst.ClassName == "BindableEvent" or inst.ClassName == "RemoteFunction" or inst.ClassName == "BindableFunction") then
            pcall(attach, inst)
            if inst.ClassName == "RemoteFunction" or inst.ClassName == "BindableFunction" then
                pcall(function()
                    task.delay(0.25, function() pcall(attach, inst) end)
                end)
            end
        end
    end
end
pcall(function()
    game.DescendantAdded:Connect(function(inst)
        local cls = inst.ClassName
        if cls == "RemoteEvent" or cls == "UnreliableRemoteEvent" or cls == "BindableEvent" or
            cls == "RemoteFunction" or cls == "BindableFunction" then
            pcall(attach, inst)
            if inst.ClassName == "RemoteFunction" or inst.ClassName == "BindableFunction" then
                pcall(function()
                    task.delay(0.25, function() pcall(attach, inst) end)
                end)
            end
        end
    end)
end)
