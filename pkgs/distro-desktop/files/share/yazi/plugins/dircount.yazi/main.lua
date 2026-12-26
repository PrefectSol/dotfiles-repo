local M = { counts = {}, order = {}, show_hidden = nil }
local MAX_CACHE = 500
local LIMIT = 1000

local get_hidden = ya.sync(function()
	return cx.active.pref.show_hidden
end)

local save = ya.sync(function(st, counts, hidden)
	if st.show_hidden ~= hidden then
		st.counts = {}
		st.order = {}
		st.show_hidden = hidden
	end
	for url, n in pairs(counts) do
		if st.counts[url] == nil then
			st.order[#st.order + 1] = url
		end
		st.counts[url] = n
	end
	while #st.order > MAX_CACHE do
		local old = table.remove(st.order, 1)
		st.counts[old] = nil
	end
	ui.render()
end)

local function is_virtual(p)
	return p == "/proc" or p == "/sys" or p == "/dev"
		or p:find("^/proc/") ~= nil or p:find("^/sys/") ~= nil or p:find("^/dev/") ~= nil
end

function M:fetch(job)
	return ya.co(function()
		local hidden = get_hidden()
		local counts, pending = {}, 0
		for _, file in ipairs(job.files) do
			local p = tostring(file.url)
			if not is_virtual(p) then
				local files = fs.read_dir(file.url, { limit = LIMIT })
				if files then
					local n = 0
					if hidden then
						n = #files
					else
						for _, f in ipairs(files) do
							if not f.name:find("^%.") then
								n = n + 1
							end
						end
					end
					counts[p] = #files >= LIMIT and (LIMIT .. "+") or n
					pending = pending + 1
					if pending >= 16 then
						save(counts, hidden)
						counts, pending = {}, 0
					end
				end
			end
			coroutine.yield(file, {})
		end
		if pending > 0 then
			save(counts, hidden)
		end
	end)
end

return M
