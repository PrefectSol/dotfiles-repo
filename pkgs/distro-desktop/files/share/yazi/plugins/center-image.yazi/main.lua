local M = {}

local function center(url, area)
	local info = ya.image_info(url)
	local cw, ch = rt.term.cell_size()
	if not info or not cw or info.w == 0 or info.h == 0 then
		return area
	end
	local iw, ih = info.w, info.h
	if info.orientation and info.orientation >= 5 and info.orientation <= 8 then
		iw, ih = ih, iw
	end
	local s = math.min(1, area.w * cw / iw, area.h * ch / ih, rt.preview.max_width / iw, rt.preview.max_height / ih)
	local w = math.min(area.w, math.ceil(iw * s / cw))
	local h = math.min(area.h, math.ceil(ih * s / ch))
	return ui.Rect {
		x = area.x + math.floor((area.w - w) / 2),
		y = area.y + math.floor((area.h - h) / 2),
		w = w,
		h = h,
	}
end

function M:peek(job)
	local now = ya.time or os.clock
	local start, url = now(), ya.file_cache(job)
	if not url or not fs.cha(url) then
		url = Url(job.file.path)
	end

	ya.sleep(math.max(0, rt.preview.image_delay / 1000 + start - now()))

	local area = job.area
	local pad = area.w > 2 and 1 or 0
	local box = ui.Rect { x = area.x + pad, y = area.y, w = math.max(1, area.w - pad * 2), h = area.h }
	local _, err = ya.image_show(url, center(url, box))
	ya.preview_widget(job, err)
end

function M:seek() end

return M
