local patterns = {
	"^text/",
	"^video/",
	"^audio/",
	"^image/",
	"^inode/.*empty$",
	"^application/pdf$",
	"^application/json",
	"^application/ndjson",
	"^application/xml",
	"^application/xhtml%+xml",
	"^application/javascript",
	"^application/typescript",
	"^application/sql",
	"^application/toml",
	"^application/yaml",
	"^application/x%-",
}

local function matches(m)
	if m:find("^application/x%-executable") or m:find("^application/x%-pie%-executable") or m:find("^application/x%-sharedlib") then
		return false
	end
	for _, p in ipairs(patterns) do
		if m:find(p) then
			return true
		end
	end
	return false
end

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
	if not m or matches(m) then
		ya.emit("open", { hovered = true })
	end
end)

return {
	entry = function()
		act()
	end,
}
