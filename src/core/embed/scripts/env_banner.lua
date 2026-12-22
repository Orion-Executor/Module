
pcall(function()
    local logged = false
    pcall(function()
        local logService = game:GetService("LogService")
        if logService and typeof(logService.Info) == "function" then
            logService:Info("Orion Ready")
            logged = true
        end
    end)
    if not logged then
        local out = (typeof(print) == "function") and print or warn
        pcall(out, "Orion Ready")
    end
end)
