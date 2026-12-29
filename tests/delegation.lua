-- 固定の送信元と相互の委譲先はBinder単体試験だけで使う。
local launch = ...
local L4 = require("L4")
local loader = L4.default_loader
local rom = launch.files.rom
local context = loader:new_channel()
local identity = loader:new_channel()
local peer = loader:new_channel()
return function(role, caps)
  if role == "manager" then
    caps.binder_mgr = context:m("rwsc")
    caps.bcred_1000_101 = identity:m("rwsc")
    caps.bto_2 = peer:m("r")
  else
    caps.linux_binder = context:m("r")
    if role ~= "denied" then caps.binder_identity = identity:m("r") end
    if role == "owner" then
      caps.bcred_2_1000_3 = peer:m("rwsc")
      caps.linux_process = launch.policy.memory(8)
    elseif role == "delegated" then
      caps.linux_process = launch.policy.memory(8) -- 同時に2つの同期要求を送る
      caps.bto_2 = peer:m("r")
      caps.linux_files = launch.files.namespace({fixture = rom("binder-linux")})
    elseif role == "fork" then
      launch.policy.allow_fork(caps, 8)
    end
  end
end
