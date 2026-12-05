local capabilities = require("slang-server._lsp.capabilities")
local client = require("slang-server._lsp.client")
local handlers = require("slang-server.handlers")

local function choose(items, title, format_item, select)
   if #items == 1 then
      select(items[1])
   else
      vim.ui.select(items, { prompt = title, format_item = format_item }, function(item)
         if item then
            select(item)
         end
      end)
   end
end

local function signal_cone(direction, description)
   return {
      desc = description,
      required_commands = { "slang.getInstances", "slang.get" .. direction .. "WithLocation" },
      context = capabilities.get_current_context,
      impl = function(_, _, bufnr)
         local lsp_client = assert(capabilities.get_client(bufnr))
         local encoding = lsp_client.offset_encoding or "utf-16"
         client.getInstances(bufnr, {
            on_failure = handlers.defaultOnFailure,
            on_success = function(paths)
               if not paths or #paths == 0 then
                  vim.notify("The selected signal is not part of the current design", vim.log.levels.INFO)
                  return
               end
               local distinct, seen = {}, {}
               for _, path in ipairs(paths) do
                  if not seen[path] then
                     seen[path] = true
                     distinct[#distinct + 1] = path
                  end
               end
               choose(distinct, "Select a signal instance", nil, function(path)
                  client.getSignalCone(bufnr, {
                     on_failure = handlers.defaultOnFailure,
                     on_success = function(items)
                        if not items or #items == 0 then
                           vim.notify("No " .. direction:lower() .. " for " .. path, vim.log.levels.INFO)
                           return
                        end
                        choose(items, direction .. " of " .. path, function(item)
                           return item.path
                        end, function(item)
                           vim.lsp.util.show_document(item.location, encoding, { focus = true })
                        end)
                     end,
                  }, path, direction)
               end)
            end,
         }, { position = vim.lsp.util.make_position_params(0, encoding) })
      end,
   }
end

return {
   drivers = signal_cone("Drivers", "Navigate to upstream signals"),
   loads = signal_cone("Loads", "Navigate to downstream signals"),
}
