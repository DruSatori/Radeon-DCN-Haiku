/*
 * Copyright 2026 Druware. Distributed under the terms of the MIT License.
 *
 * bigcursor: the P2c.5 (b) size check, a test tool (not in the package). One window, two
 * halves, each with its own BCursor from a B_RGBA32 bitmap: left 96x96 yellow (fits the 128
 * limit, so the hardware cursor: red with cursor_tint), right 160x160 cyan (over the limit, so
 * app_server draws it in software: still cyan). 1-px black outline and a black cross through
 * the hotspot at the centre. Build on the box: g++ bigcursor.cpp -lbe -o ~/bigcursor
 */
#include <Application.h>
#include <Bitmap.h>
#include <Cursor.h>
#include <View.h>
#include <Window.h>

static BCursor*
make_cursor(int n, uint32 colour)
{
	BBitmap bitmap(BRect(0, 0, n - 1, n - 1), B_RGBA32);
	uint32* px = (uint32*)bitmap.Bits();
	int pitch = bitmap.BytesPerRow() / 4, c = n / 2;
	for (int y = 0; y < n; y++)
		for (int x = 0; x < n; x++) {
			bool black = x == 0 || y == 0 || x == n - 1 || y == n - 1 || x == c || y == c;
			px[y * pitch + x] = black ? 0xff000000 : colour;	/* opaque: premultiplied as is */
		}
	return new BCursor(&bitmap, BPoint(c, c));
}

class HalfView : public BView {
public:
	HalfView(BRect frame)
		: BView(frame, "halves", B_FOLLOW_ALL, B_WILL_DRAW),
		fSmall(make_cursor(96, 0xffffff00)), fBig(make_cursor(160, 0xff00ffff)), fCurrent(NULL)
	{
		SetViewColor(216, 216, 216);
	}

	void Draw(BRect)
	{
		float mid = Bounds().Width() / 2;
		StrokeLine(BPoint(mid, 0), BPoint(mid, Bounds().bottom));
		DrawString("96x96 yellow: hardware", BPoint(10, 20));
		DrawString("160x160 cyan: software", BPoint(mid + 10, 20));
	}

	void MouseMoved(BPoint where, uint32 transit, const BMessage*)
	{
		if (transit == B_EXITED_VIEW || transit == B_OUTSIDE_VIEW) {
			fCurrent = NULL;
			return;
		}
		BCursor* want = where.x < Bounds().Width() / 2 ? fSmall : fBig;
		if (want != fCurrent)	/* one shape change per half crossed, not per move */
			SetViewCursor(fCurrent = want);
	}

private:
	BCursor* fSmall;
	BCursor* fBig;
	BCursor* fCurrent;
};

int
main()
{
	BApplication app("application/x-vnd.Druware-bigcursor");
	BWindow* w = new BWindow(BRect(100, 100, 900, 500), "bigcursor", B_TITLED_WINDOW,
		B_QUIT_ON_WINDOW_CLOSE);
	w->AddChild(new HalfView(w->Bounds()));
	w->Show();
	app.Run();
	return 0;
}
