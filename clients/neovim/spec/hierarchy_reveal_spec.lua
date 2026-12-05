-- SPDX-License-Identifier: MIT
describe("Hierarchy reveal", function()
   it("keeps mounted branches on repeated reveals and safely replaces changed children", function()
      local hierarchy = require("slang-server.navigation.hierarchy")
      local navigation = require("slang-server.navigation")
      local client = require("slang-server._lsp.client")
      local old_hierarchy, old_navigation = hierarchy.state, navigation.state
      local old_get_scopes = client.getScopes
      local windows = {}
      hierarchy.state = { generation = 0 }
      navigation.state = {}
      local ok, err = pcall(function()
         local function node(name, children)
            return { instName = name, kind = "Instance", children = children }
         end
         local roots = { children = { node("top") } }
         local branches = { children = { node("left"), node("right") } }
         local left = { roots, branches, { children = { node("leaf") } }, { children = { node("member") } } }
         local right = { roots, branches, { children = { node("sub") } }, { children = { node("wire") } } }
         client.getScopes = function(_, callbacks, args)
            callbacks.on_success(args.hierPath == "top.right.sub" and right or left)
         end
         local buf = vim.api.nvim_create_buf(false, true)
         local win = vim.api.nvim_open_win(buf, false, { relative = "editor", width = 36, height = 9, row = 0, col = 0 })
         table.insert(windows, win)
         local tree = require("nui.tree")({
            bufnr = buf,
            nodes = {},
            get_node_id = function(item) return item._uid end,
            prepare_node = function(item) return item.path or "Loading" end,
         })
         navigation.state.sv_buf = { bufnr = buf }
         navigation.state.open = true
         hierarchy.state.split = { winid = win }
         hierarchy.state.tree = tree
         local calls = 0
         local set_nodes = tree.set_nodes
         tree.set_nodes = function(...)
            calls = calls + 1
            return set_nodes(...)
         end
         hierarchy.reveal("top.left.leaf", { select = true })
         local leftNode = assert(tree:get_node("top.left.leaf"))
         local before = calls
         hierarchy.reveal("top.left.leaf", { select = true })
         assert(calls == before and tree:get_node("top.left.leaf") == leftNode)
         hierarchy.reveal("top.right.sub", { select = true })
         assert(tree:get_node("top.left.leaf") == leftNode)
         assert(leftNode:is_expanded() and tree:get_node("top.left.leaf.member"))
         local lines = vim.api.nvim_buf_get_lines(buf, 0, -1, false)
         assert(lines[vim.api.nvim_win_get_cursor(win)[1]] == "top.right.sub")
         before = calls
         hierarchy.reveal("top.left.leaf", { select = true })
         assert(calls == before and tree:get_node("top.left.leaf") == leftNode)
         local changed = { roots, { children = { node("left"), node("new_right") } }, left[3], left[4] }
         client.getScopes = function(_, callbacks) callbacks.on_success(changed) end
         hierarchy.reveal("top.left.leaf", { select = true })
         assert(tree:get_node("top.new_right") and not tree:get_node("top.right"))
         assert(tree:get_node("top.left.leaf"):is_expanded() and tree:get_node("top.left.leaf.member"))
      end)
      for _, win in ipairs(windows) do
         if vim.api.nvim_win_is_valid(win) then
            vim.api.nvim_win_close(win, true)
         end
      end
      hierarchy.state, navigation.state = old_hierarchy, old_navigation
      client.getScopes = old_get_scopes
      assert(ok, err)
   end)
end)
