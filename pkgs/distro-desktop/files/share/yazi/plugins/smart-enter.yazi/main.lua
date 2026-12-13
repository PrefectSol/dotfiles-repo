local act = ya.sync(function()
	local h = cx.active.current.hovered
	if not h then
		return
	end
	if h.cha.is_dir then
		ya.emit("enter", {})
		return
	end
	local m = h:mime()
	if m and (m:find("^text/") or m:find("^inode/.*empty") or m:find("^application/json") or m:find("^application/ndjson") or m:find("^application/x%-ndjson") or m:find("^application/javascript") or m:find("^application/xml") or m:find("^application/x%-shellscript") or m:find("^application/toml") or m:find("^application/yaml") or m:find("^application/x%-yaml")) then
		ya.emit("open", { hovered = true })
	end
end)

return {
	entry = function()
		act()
	end,
}
