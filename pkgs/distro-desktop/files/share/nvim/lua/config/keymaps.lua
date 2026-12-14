vim.keymap.set("n", "<C-LeftMouse>", function()
	local pos = vim.fn.getmousepos()
	if pos.winid > 0 then
		vim.api.nvim_set_current_win(pos.winid)
		vim.api.nvim_win_set_cursor(pos.winid, { pos.line, math.max(0, pos.column - 1) })
		vim.lsp.buf.definition()
	end
end, { desc = "Goto Definition (Ctrl+Click)" })
