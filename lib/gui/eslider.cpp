#include <lib/gui/eslider.h>
#include <algorithm>
#include <cmath>

eSlider::eSlider(eWidget *parent)
	:eWidget(parent), m_have_border_color(false), m_have_foreground_color(false), m_have_background_color(false), m_pixel_mode(false),
	m_min(0), m_max(0), m_value(0), m_start(0), m_orientation(orHorizontal), m_orientation_swapped(0),
	m_border_width(0)
{
}

void eSlider::setPixmap(ePtr<gPixmap> &pixmap)
{
	setPixmap(pixmap.operator->());
}

void eSlider::setPixmap(gPixmap *pixmap)
{
	m_pixmap = pixmap;
	event(evtChangedSlider);
}

void eSlider::setBackgroundPixmap(ePtr<gPixmap> &pixmap)
{
	setBackgroundPixmap(pixmap.operator->());
}

void eSlider::setBackgroundPixmap(gPixmap *pixmap)
{
	m_backgroundpixmap = pixmap;
	invalidate();
}

void eSlider::setRingWidth(int pixel)
{
	m_ring_width = pixel;
	m_ring = nullptr;
	invalidate();
}

void eSlider::setRingStart(int degrees)
{
	m_ring_start = degrees;
	m_ring = nullptr;
	invalidate();
}

void eSlider::setBorderWidth(int pixel)
{
	m_border_width=pixel;
	invalidate();
}

void eSlider::setBorderColor(const gRGB &color)
{
	m_border_color=color;
	m_have_border_color=true;
	m_ring = nullptr;
	invalidate();
}

void eSlider::setForegroundColor(const gRGB &color)
{
	m_foreground_color = color;
	m_have_foreground_color = true;
	m_ring = nullptr;
	invalidate();
}

void eSlider::setBackgroundColor(const gRGB &col)
{
	m_background_color = col;
	m_have_background_color = true;
	invalidate();
}

// gradient direction as set by the skin; falls back to the slider's own axis when unset
uint8_t eSlider::gradientDirection(uint8_t direction) const
{
	if (direction == 1 || direction == 2)
		return direction;
	return m_orientation == orHorizontal ? 2 : 1;
}

void eSlider::paintRing(gPainter &painter, ePtr<eWindowStyle> &style)
{
	const eSize s = size();
	if (!m_ring || m_ring->size() != s)
	{
		m_ring = new gPixmap(s, 32, gPixmap::accelNever);

		auto clamp = [](float v) { return std::max(0.0f, std::min(1.0f, v)); };
		auto fraction = [&](int v) { return m_min < m_max ? clamp(((double)v - m_min) / ((double)m_max - m_min)) : 0.0f; };
		const int diameter = std::min(s.width(), s.height());
		const float circle = 2 * (float)M_PI, cx = s.width() / 2.0f, cy = s.height() / 2.0f, outer = diameter / 2.0f;
		const float width = std::min((float)(m_ring_width > 0 ? m_ring_width : std::max(1, diameter / 10)), outer);
		const float inner = outer - width, mid = outer - width / 2;
		const bool round = inner >= width / 2;
		const float dir = m_orientation_swapped ? -1 : 1;
		const float from = fraction(m_have_start ? m_start : m_min), fill = fraction(m_value) - from;
		const float a0 = dir * m_ring_start * circle / 360 + from * circle, a1 = a0 + fill * circle;
		const float x0 = sinf(a0), y0 = -cosf(a0), x1 = sinf(a1), y1 = -cosf(a1);

		const gRGB fg = m_have_foreground_color ? m_foreground_color : style->getColor(eWindowStyle::styleLabel);
		const gRGB track = m_have_border_color ? m_border_color : gRGB(0, 0, 0, 255);

		for (int y = 0; y < s.height(); ++y)
		{
			gRGB *dst = (gRGB*)((uint8_t*)m_ring->surface->data + y * m_ring->surface->stride);
			for (int x = 0; x < s.width(); ++x, ++dst)
			{
				const float dx = dir * (x + 0.5f - cx), dy = y + 0.5f - cy, r = hypotf(dx, dy);
				const float ring = clamp(std::min(outer + 0.5f - r, inner > 0 ? r - inner + 0.5f : 1.0f));
				float arc = fill >= 1 ? ring : 0;
				if (ring > 0 && fill > 0 && fill < 1)
				{
					const float angle = (atan2f(dx, -dy) - a0) / circle;
					const bool inside = angle - floorf(angle) <= fill;
					auto distance = [&](float ex, float ey) { return round ? hypotf(dx - mid * ex, dy - mid * ey) : dx * ex + dy * ey > 0 ? fabsf(dx * ey - dy * ex) : r; };
					const float d = std::min(distance(x0, y0), distance(x1, y1));
					if (round)
						arc = inside ? ring : clamp(width / 2 + 0.5f - d);
					else
						arc = ring * clamp(inside ? 0.5f + d : 0.5f - d);
				}
				const float a = arc * (255 - fg.a) / 255;
				const float b = std::max(0.0f, ring - a) * (255 - track.a) / 255;
				if (a + b > 0)
					*dst = gRGB((fg.r * a + track.r * b) / (a + b) + 0.5f, (fg.g * a + track.g * b) / (a + b) + 0.5f, (fg.b * a + track.b * b) / (a + b) + 0.5f, (a + b) * 255 + 0.5f);
				else
					*dst = 0;
			}
		}
	}
	painter.blit(m_ring, ePoint(0, 0), eRect(), gPainter::BT_ALPHABLEND);
}

int eSlider::event(int event, void *data, void *data2)
{
	switch (event)
	{
	case evtPaint:
	{
		ePtr<eWindowStyle> style;

		eSize s(size());
		getStyle(style);

		if (m_orientation == orCircular)
		{
			eWidget::m_have_background_color = m_have_background_color;
			eWidget::m_background_color = m_background_color;
			eWidget::event(evtPaint, data, data2);
			paintRing(*(gPainter*)data2, style);
			return 0;
		}

		/* paint background */
		int cornerRadius = getCornerRadius();
		// an alphablended slider with its own background colour must not
		// first paint the opaque style background underneath it
		const bool blendBg = m_alphaBlend && m_have_background_color;
		if(!cornerRadius && !isGradientSet() && !blendBg) // don't call eWidget paint if radius or gradient
			eWidget::event(evtPaint, data, data2);

		gPainter &painter = *(gPainter*)data2;
		const int pixmapBlend = (isTransparent() || m_alphaBlend) ? gPainter::BT_ALPHABLEND : 0;

		bool drawborder = m_border_width;


		if (m_backgroundpixmap)
		{
			if (cornerRadius)
				painter.setRadius(cornerRadius, getCornerRadiusEdges());
			painter.blit(m_backgroundpixmap, ePoint(0, 0), eRect(), pixmapBlend);
		} else if(m_have_background_color && !cornerRadius && !m_background_gradient_set) {
			painter.setBackgroundColor(m_background_color);
			if (m_alphaBlend)
				painter.drawRectangle(eRect(ePoint(0, 0), s), true);
			else
				painter.clear();
		}

		// a transparent rounded slider without a background of its own has no track to
		// paint: drawing one anyway uses whatever colour the painter last had and
		// overwrites everything stacked beneath it (e.g. layered progress bars)
		const bool noTrack = isTransparent() && !m_have_background_color && !m_background_gradient_set && !drawborder;
		if((cornerRadius || m_background_gradient_set) && !noTrack)
		{
			if(m_have_background_color) {
				painter.setBackgroundColor(m_background_color);
			} 
			painter.setRadius(cornerRadius, getCornerRadiusEdges());

			if (drawborder && cornerRadius && isTransparent() && !m_have_background_color && !m_background_gradient_set)
			{
				// transparent with a border but without a background: draw the frame only,
				// a filled one would hide the sliders stacked beneath it
				const gRGB borderColor = m_have_border_color ? m_border_color : style->getColor(eWindowStyle::styleLabel);
				painter.setRadius(std::min(cornerRadius, std::min(s.width(), s.height()) / 2), getCornerRadiusEdges());
				painter.setBorder(borderColor, m_border_width);
				painter.setBackgroundColor(gRGB(0, 0, 0, 0xFF)); // fully transparent interior
				painter.drawRectangle(eRect(ePoint(0, 0), s));
				drawborder = false;
			}
			else if (drawborder)
			{
				if (m_have_border_color)
					painter.setBackgroundColor(m_border_color);
				else
				{
					gRGB color = style->getColor(eWindowStyle::styleLabel);
					painter.setBackgroundColor(color);
				}
				painter.drawRectangle(eRect(ePoint(0, 0), size()));
				if(m_background_gradient_set) {
						painter.setGradient(m_background_gradient_colors, gradientDirection(m_background_gradient_direction), m_background_gradient_alphablend, 0);
				}
				else
					painter.setBackgroundColor(m_have_background_color ? m_background_color : gRGB(0, 0, 0));
				painter.setRadius(cornerRadius, getCornerRadiusEdges());
				painter.drawRectangle(eRect(m_border_width, m_border_width, size().width() - m_border_width * 2, size().height() - m_border_width * 2));
				drawborder = false;
			}
			else {
				painter.drawRectangle(eRect(ePoint(0, 0), size()));
			}
		}

		style->setStyle(painter, eWindowStyle::styleLabel); // TODO - own style

		if (!m_pixmap)
		{
			if (cornerRadius || m_foreground_gradient_set)
			{
				if (m_foreground_gradient_set)
				{
						// unless fullColor, the gradient spans the whole bar, not just the filled part
						const uint8_t dir = gradientDirection(m_foreground_gradient_direction);
						const int fullSize = m_foreground_gradient_fullcolor ? 0 : (dir == 2 ? size().width() : size().height());
						painter.setGradient(m_foreground_gradient_colors, dir, m_foreground_gradient_alphablend, fullSize);
				}
				else
				{
					if (m_have_foreground_color)
					{
						painter.setBackgroundColor(m_foreground_color);
					}
					
				}
				if (cornerRadius)
					painter.setRadius(cornerRadius, getCornerRadiusEdges());
				eRect rect = eRect(m_currently_filled.extends);
				if (m_orientation == orHorizontal)
					rect.setHeight(size().height()-m_border_width*2);
				else
					rect.setWidth(size().width()-m_border_width*2);
				// blend the rounded fill over what is behind it, otherwise the edge pixels
				// overwrite instead of mixing and stacked sliders show their backdrop
				painter.drawRectangle(rect, !m_foreground_gradient_set && m_alphaBlend);
			}
			else if (m_alphaBlend && m_have_foreground_color) {
				painter.setBackgroundColor(m_foreground_color);
				for (const eRect &r : m_currently_filled.rects)
					painter.drawRectangle(r, true);
			}
			else {
				if (m_have_foreground_color)
					painter.setForegroundColor(m_foreground_color);
				painter.fill(m_currently_filled);
			}
		}
		else {

			if (cornerRadius)
				painter.setRadius(cornerRadius, getCornerRadiusEdges());
			painter.blit(m_pixmap, ePoint(0, 0), m_currently_filled.extends, pixmapBlend);
		}

		if(drawborder) {
			if (m_have_border_color)
				painter.setForegroundColor(m_border_color);

			painter.fill(eRect(0, 0, s.width(), m_border_width));
			painter.fill(eRect(0, m_border_width, m_border_width, s.height() - m_border_width));
			painter.fill(eRect(m_border_width, s.height() - m_border_width, s.width() - m_border_width, m_border_width));
			painter.fill(eRect(s.width() - m_border_width, m_border_width, m_border_width, s.height() - m_border_width));
		}

		return 0;
	}
	case evtChangedSlider:
	{
		if (m_orientation == orCircular)
		{
			m_ring = nullptr;
			invalidate();
			return 0;
		}

		int num_pix = 0, start_pix = 0;
		gRegion old_currently_filled = m_currently_filled;

		int pixsize = (m_orientation == orHorizontal) ? size().width() : size().height();

		if (m_min < m_max)
		{
			int val_range = m_max - m_min;
			num_pix = (pixsize * (m_value - m_start) + val_range - 1) / val_range; /* properly round up */
			start_pix = (pixsize * m_start + val_range - 1) / val_range;

			if (m_orientation_swapped)
				start_pix = pixsize - num_pix - start_pix;
		}

		if  (start_pix < 0)
		{
			num_pix += start_pix;
			start_pix = 0;
		}

		if (num_pix < 0)
			num_pix = 0;

		if (m_orientation == orHorizontal)
			m_currently_filled = eRect(start_pix + m_border_width, m_border_width, num_pix, pixsize);
		else
			m_currently_filled = eRect(m_border_width, start_pix + m_border_width, pixsize, num_pix);

		const int cornerRadius = getCornerRadius();

		if (cornerRadius)
		{
			invalidate(old_currently_filled);
			invalidate(m_currently_filled);
		}
		else
		{
			// redraw what *was* filled before and now isn't.
			invalidate(m_currently_filled - old_currently_filled);
			// redraw what wasn't filled before and is now.
			invalidate(old_currently_filled - m_currently_filled);
		}

		return 0;
	}
	default:
		return eWidget::event(event, data, data2);
	}
}

void eSlider::setValue(int value)
{
	m_value = value;
	event(evtChangedSlider);
}

void eSlider::setStartEnd(int start, int end, bool pixel)
{
	m_value = end;
	m_start = start;
	m_have_start = true;
	event(evtChangedSlider);
}

void eSlider::setOrientation(int orientation, int swapped)
{
	if (m_orientation != orientation)
		invalidate();
	m_orientation = orientation;
	m_orientation_swapped = swapped;
	event(evtChangedSlider);
}

void eSlider::setRange(int min, int max)
{
	m_min = min;
	m_max = max;
	event(evtChangedSlider);
}

void eSlider::setForegroundGradient(const gRGB &startcolor, const gRGB &midcolor, const gRGB &endcolor, uint8_t direction, bool alphablend, bool fullColor)
{
	m_foreground_gradient_colors = {startcolor, midcolor, endcolor};
	m_foreground_gradient_direction = direction;
	m_foreground_gradient_alphablend = alphablend;
	m_foreground_gradient_fullcolor = fullColor;
	m_foreground_gradient_set = true;
	invalidate();
}

void eSlider::setForegroundGradient(const std::vector<gRGB> &colors, uint8_t direction, bool alphablend, bool fullColor)
{
	m_foreground_gradient_colors = colors;
	m_foreground_gradient_direction = direction;
	m_foreground_gradient_alphablend = alphablend;
	m_foreground_gradient_fullcolor = fullColor;
	m_foreground_gradient_set = true;
	invalidate();
}

void eSlider::setBackgroundGradient(const gRGB &startcolor, const gRGB &midcolor, const gRGB &endcolor, uint8_t direction, bool alphablend)
{
	m_background_gradient_colors = {startcolor, midcolor, endcolor};
	m_background_gradient_direction = direction;
	m_background_gradient_alphablend = alphablend;
	m_background_gradient_set = true;
	invalidate();
}

void eSlider::setBackgroundGradient(const std::vector<gRGB> &colors, uint8_t direction, bool alphablend)
{
	m_background_gradient_colors = colors;
	m_background_gradient_direction = direction;
	m_background_gradient_alphablend = alphablend;
	m_background_gradient_set = true;
	invalidate();
}
