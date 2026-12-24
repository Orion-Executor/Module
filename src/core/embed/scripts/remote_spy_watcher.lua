if rawget(getgenv(), "__orion_remote_spy_watcher") == 1 then
    return
end
getgenv().__orion_remote_spy_watcher = 1
local function attach(inst)
    local cls = inst.ClassName
    if cls == "RemoteEvent" or cls == "UnreliableRemoteEvent" then
        inst.OnClientEvent:Connect(function(...)
            __orion_remote_spy_incoming(inst, "OnClientEvent", ...)
        end)
    elseif cls == "BindableEvent" then
        inst.Event:Connect(function(...)
            __orion_remote_spy_incoming(inst, "Event", ...)
        end)
    end
end
local ok, list = pcall(function() return game:GetDescendants() end)
if ok then
    for _, inst in ipairs(list) do
        if typeof(inst) == "Instance" and (inst.ClassName == "RemoteEvent" or inst.ClassName == "UnreliableRemoteEvent" or inst.ClassName == "BindableEvent") then
            pcall(attach, inst)
        end
    end
end
pcall(function()
    game.DescendantAdded:Connect(function(inst)
        local cls = inst.ClassName
        if cls == "RemoteEvent" or cls == "UnreliableRemoteEvent" or cls == "BindableEvent" then
            pcall(attach, inst)
        end
    end)
end)
