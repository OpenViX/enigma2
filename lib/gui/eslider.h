#ifndef __lib_gui_eslider_h
#define __lib_gui_eslider_h

#include <lib/gui/ewidget.h>

class eSlider: public eWidget
{
public:
	eSlider(eWidget *parent);
	void setValue(int val);
	void setStartEnd(int start, int end, bool pixel = false);
	void setRange(int min, int max);
	enum { orHorizontal, orVertical, orCircular };
	void setOrientation(int orientation, int swapped = 0);
	void setRingWidth(int pixel);
	void setRingStart(int degrees);
	void setBorderWidth(int pixel);
	void setBorderColor(const gRGB &color);
	void setForegroundColor(const gRGB &color);
	void setBackgroundColor(const gRGB &col) override;
	void setPixmap(gPixmap *pixmap);
	void setPixmap(ePtr<gPixmap> &pixmap);
	void setBackgroundPixmap(gPixmap *pixmap);
	void setBackgroundPixmap(ePtr<gPixmap> &pixmap);
	void setForegroundGradient(const gRGB &startcolor, const gRGB &midcolor, const gRGB &endcolor, uint8_t direction, bool alphablend, bool fullColor = false);
	void setForegroundGradient(const std::vector<gRGB> &colors, uint8_t direction, bool alphablend, bool fullColor = false);
	void setBackgroundGradient(const gRGB &startcolor, const gRGB &midcolor, const gRGB &endcolor, uint8_t direction, bool alphablend);
	void setBackgroundGradient(const std::vector<gRGB> &colors, uint8_t direction, bool alphablend);
protected:
	int event(int event, void *data=0, void *data2=0);
private:
	enum eSliderEvent
	{
		evtChangedSlider = evtUserWidget
	};
	bool m_have_border_color, m_have_foreground_color, m_have_background_color, m_pixel_mode;
	int m_min, m_max, m_value, m_start, m_orientation, m_orientation_swapped, m_border_width, m_scale = 0;
	ePtr<gPixmap> m_pixmap, m_backgroundpixmap;

	gRegion m_currently_filled;
	gRGB m_border_color, m_foreground_color, m_background_color;

	int m_ring_width = 0, m_ring_start = 0;
	bool m_have_start = false;
	ePtr<gPixmap> m_ring;
	void paintRing(gPainter &painter, ePtr<eWindowStyle> &style);

	uint8_t gradientDirection(uint8_t direction) const;
	bool m_background_gradient_set = false;
	bool m_background_gradient_alphablend = false;
	uint8_t m_background_gradient_direction = 0;
	std::vector<gRGB> m_background_gradient_colors;

	bool m_foreground_gradient_set = false;
	bool m_foreground_gradient_alphablend = false;
	bool m_foreground_gradient_fullcolor = false;
	uint8_t m_foreground_gradient_direction = 0;
	std::vector<gRGB> m_foreground_gradient_colors;
};

#endif
