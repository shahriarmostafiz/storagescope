// Tests for the parts of PhotoCrop that can break quietly. Run with:  build.bat test
//   tests.exe            runs the checks below, exit code 0 = all passed
//   tests.exe name <folder>   prints the name box the finder chooses on every page of a folder
//   tests.exe <folder>   prints what auto-detect would do for every image in a folder (for tuning)
#include "core.h"
#include <cstdio>
#include <cstdlib>

static int g_fail = 0, g_run = 0;
#define CHECK(cond, name) do { g_run++; if (!(cond)) { g_fail++; printf("FAIL: %s\n", name); } else printf("ok:   %s\n", name); } while (0)

// A page like a scanned form: lines of text and one coloured photo block at (px,py,pw,ph).
static void MakePage(const fs::path& file, int px, int py, int pw, int ph) {
    Bitmap bmp(1240, 1754, PixelFormat32bppARGB);
    {
        Graphics g(&bmp);
        g.Clear(Color(255, 255, 255));
        Font font(L"Arial", 22.0f, FontStyleRegular, UnitPixel);
        SolidBrush black(Color(255, 0, 0, 0));
        Pen pen(Color(255, 0, 0, 0), 3);
        for (int i = 0; i < 14; i++) {
            g.DrawString(L"Name / Address / Date of birth handwritten text here", -1, &font, PointF(60, (REAL)(150 + i * 90)), &black);
            g.DrawLine(&pen, 60, 190 + i * 90, 900, 190 + i * 90);
        }
        LinearGradientBrush photo(Rect(px, py, pw, ph), Color(255, 70, 130, 180), Color(255, 210, 180, 140), LinearGradientModeVertical);
        g.FillRectangle(&photo, px, py, pw, ph);
        SolidBrush face(Color(255, 205, 133, 63));
        g.FillEllipse(&face, px + pw * 3 / 10, py + ph / 5, pw * 2 / 5, ph * 7 / 20);
    }
    CLSID jpg;
    GetEncoder(L"image/jpeg", &jpg);
    bmp.Save(file.c_str(), &jpg, nullptr);
}

static bool Near(const Sel& s, double x0, double y0, double x1, double y1, double tol = 0.03) {
    return s.has && fabs(s.x0 - x0) <= tol && fabs(s.y0 - y0) <= tol && fabs(s.x1 - x1) <= tol && fabs(s.y1 - y1) <= tol;
}

static Item Make(const wchar_t* name, char src, bool saved, bool has) {
    Item i;
    i.path = fs::path(L"C:/scans") / name;
    i.src = src;
    i.saved = saved;
    if (has) i.sel = {0.1, 0.2, 0.3, 0.4, true};
    return i;
}

static void TestDetection(const fs::path& tmp) {
    fs::path page = tmp / L"page.jpg";
    MakePage(page, 900, 120, 260, 330);
    const double ex0 = 900 / 1240.0, ey0 = 120 / 1754.0, ex1 = 1160 / 1240.0, ey1 = 450 / 1754.0;
    {
        Bitmap b(page.c_str());
        Analysis a;
        Sel s;
        CHECK(Analyze(b, a) && FindStrict(a, s) && Near(s, ex0, ey0, ex1, ey1), "strict detection finds the photo within 3% on a generated page");
        Sel guess;
        CHECK(FindNear(a, ex1 - ex0, ey1 - ey0, guess) && Near(guess, ex0, ey0, ex1, ey1, 0.05), "size-prior search lands on the same photo");
    }
    // the real two-pass job and the save job, end to end on 8 pages (some with a slightly different photo size)
    fs::path src = tmp / L"src", dst = tmp / L"dst";
    fs::create_directories(src);
    fs::create_directories(dst);
    Job j;
    for (int k = 0; k < 8; k++) {
        fs::path f = src / (L"p" + std::to_wstring(k) + L".jpg");
        MakePage(f, 880 + k * 4, 110 + k * 3, 260 + (k % 2) * 20, 330 + (k % 2) * 20);
        j.paths.push_back(f);
    }
    j.todo.assign(j.paths.size(), 1);
    g_cancel = false;
    RunDetect(j);
    int autoN = 0;
    for (size_t i = 0; i < j.paths.size(); i++) autoN += j.src[i] == S_AUTO && Near(j.sel[i], ex0, ey0, ex1 + 0.03, ey1 + 0.03, 0.05);
    CHECK(autoN == 8, "detect job marks all 8 generated pages as auto with a box on the photo");
    j.dst = dst;
    j.todo.assign(j.paths.size(), 1);
    RunSave(j);
    int saved = 0;
    for (size_t i = 0; i < j.paths.size(); i++) {
        fs::path out = dst / j.paths[i].filename();
        Bitmap o(out.c_str());
        saved += j.done[i] && o.GetLastStatus() == Ok && o.GetWidth() > 200 && o.GetWidth() < 330 && o.GetHeight() > 280 && o.GetHeight() < 420;
    }
    CHECK(saved == 8, "save job writes 8 cropped files with the same names and photo-sized dimensions");
}

// the border fit, with the face box given by hand (a drawn page has no real face)
static void TestFit() {
    const int W = 1240, H = 1754;
    const double x = 900, y = 120, w = 260, h = 330;
    for (int tilt : {0, 4}) {
        Bitmap page(W, H, PixelFormat32bppARGB);
        {
            Graphics g(&page);
            g.Clear(Color(255, 245, 245, 245));
            g.TranslateTransform((REAL)(x + w / 2), (REAL)(y + h / 2));
            g.RotateTransform((REAL)tilt);
            SolidBrush blue(Color(255, 40, 110, 200));
            g.FillRectangle(&blue, (REAL)(-w / 2), (REAL)(-h / 2), (REAL)w, (REAL)h);
        }
        double fw = w / 2.3, cx = x + w / 2, cy = y + 1.15 * fw;
        RectF face((REAL)((cx - fw / 2) / W), (REAL)((cy - fw / 2) / H), (REAL)(fw / W), (REAL)(fw / H));
        Sel s;
        double score;
        bool strong = false;
        bool ok = FitPhoto(page, face, w / W, s, score, strong) && strong;
        if (!tilt) CHECK(ok && !s.quad && Near(s, x / W, y / H, (x + w) / W, (y + h) / H, 0.006), "face fit puts the box on the photo borders");
        else CHECK(ok && s.quad && s.qy[1] > s.qy[0] && fabs((s.qy[1] - s.qy[0]) * H - w * sin(4 * 3.14159265 / 180)) < 8, "face fit follows a tilted photo with a four-corner shape");
    }
}

static void TestExportSet() {
    std::vector<Item> it = {
        Make(L"a.jpg", S_AUTO, false, true),   // new auto box            -> export
        Make(L"b.jpg", S_AUTO, true, true),    // exported, unchanged     -> skip
        Make(L"c.jpg", S_USER, false, true),   // edited by the user      -> export
        Make(L"d.jpg", S_GUESS, false, true),  // unconfirmed guess       -> only with withGuess
        Make(L"e.jpg", S_NONE, false, false),  // no box                  -> never
        Make(L"f.jpg", S_GUESS, true, true),   // exported guess          -> only when exporting all
    };
    auto r = ExportSet(it, false, false);
    CHECK(r[0] && !r[1] && r[2] && !r[3] && !r[4] && !r[5], "changed-only export writes new/edited images and skips exported and unconfirmed ones");
    r = ExportSet(it, true, false);
    CHECK(r[0] && !r[1] && r[2] && r[3] && !r[4] && !r[5], "changed-only export with guesses also writes unconfirmed guesses");
    r = ExportSet(it, false, true);
    CHECK(r[0] && r[1] && r[2] && r[3] && !r[4] && r[5], "export-all writes every image that has a box, and never one without");
}

static void TestStatus() {
    Item done = Make(L"a.jpg", S_AUTO, true, true);       // confident box, exported            -> done
    Item userDone = Make(L"b.jpg", S_USER, true, true);   // confirmed by the user, exported    -> done
    Item waiting = Make(L"c.jpg", S_AUTO, false, true);   // box not exported yet                -> waiting
    Item guessOut = Make(L"d.jpg", S_GUESS, true, true);  // exported, but only a guess          -> review
    Item guessNew = Make(L"e.jpg", S_GUESS, false, true); // guess not exported                  -> review
    Item none = Make(L"f.jpg", S_NONE, false, false);     // no photo found                      -> missing
    Item failed = Make(L"g.jpg", S_AUTO, false, true);    // export failed                       -> missing
    failed.failed = true;
    CHECK(StatusOf(done) == ST_DONE && StatusOf(userDone) == ST_DONE && StatusOf(waiting) == ST_WAITING, "status: exported images are done, unexported boxes are waiting");
    CHECK(StatusOf(guessOut) == ST_REVIEW && StatusOf(guessNew) == ST_REVIEW, "status: a guess needs a better crop whether or not it was exported");
    CHECK(StatusOf(none) == ST_MISSING && StatusOf(failed) == ST_MISSING, "status: no box or a failed export counts as not completed");
    std::vector<Item> all = {done, userDone, waiting, guessOut, guessNew, none, failed};
    int n[4] = {0, 0, 0, 0};
    for (auto& i : all) for (int f = 0; f < 4; f++) n[f] += InFilter(i, f);
    CHECK(n[0] == 7 && n[1] == 2 && n[2] == 2 && n[3] == 2, "filter tabs: All shows everything, Done 2, Needs better crop 2, Not completed 2");
    guessOut.sel = {0.2, 0.2, 0.4, 0.4, true};
    guessOut.src = S_USER; guessOut.saved = false;  // the operator fixed it: it leaves the Review tab and waits for export
    CHECK(StatusOf(guessOut) == ST_WAITING && !InFilter(guessOut, 2), "status: a corrected guess moves out of the review list");
}

// A skewed, tilted green shape on a white page with a black dot near its top-left corner: straightening it must give an
// upright rectangle of the right size that is all shape (no page), with the dot still top-left.
static void TestWarp(const fs::path& tmp) {
    const int W = 800, H = 600;
    const double px[4] = {200, 600, 560, 150}, py[4] = {100, 160, 500, 420};  // TL, TR, BR, BL in pixels
    Bitmap bmp(W, H, PixelFormat32bppARGB);
    {
        Graphics g(&bmp);
        g.Clear(Color(255, 255, 255));
        g.SetSmoothingMode(SmoothingModeNone);
        PointF poly[4];
        for (int i = 0; i < 4; i++) poly[i] = PointF((REAL)px[i], (REAL)py[i]);
        SolidBrush green(Color(255, 40, 170, 90)), black(Color(255, 0, 0, 0));
        g.FillPolygon(&green, poly, 4);
        double mx = px[0] + 0.1 * (px[1] - px[0]) + 0.1 * (px[3] - px[0]), my = py[0] + 0.1 * (py[1] - py[0]) + 0.1 * (py[3] - py[0]);
        g.FillEllipse(&black, (REAL)(mx - 10), (REAL)(my - 10), 20.0f, 20.0f);
    }
    Sel s;
    s.has = true;
    ToQuad(s);
    for (int i = 0; i < 4; i++) { s.qx[i] = px[i] / W; s.qy[i] = py[i] / H; }
    QuadBounds(s);
    int ow, oh;
    QuadSize(s, W, H, ow, oh);
    CHECK(abs(ow - 411) <= 2 && abs(oh - 333) <= 2, "free shape: output size is the shape's real width and height");
    auto out = WarpQuad(bmp, s);
    bool ok = out && (int)out->GetWidth() == ow && (int)out->GetHeight() == oh;
    int white = 0, dark = 0;
    double sx = 0, sy = 0;
    if (ok)
        for (int y = 0; y < oh; y++)
            for (int x = 0; x < ow; x++) {
                Color c;
                out->GetPixel(x, y, &c);
                white += c.GetR() > 235 && c.GetG() > 235 && c.GetB() > 235;
                if (c.GetR() < 60 && c.GetG() < 60 && c.GetB() < 60) { dark++; sx += x; sy += y; }
            }
    CHECK(ok && white < ow * oh / 50, "free shape: the straightened image contains the shape only, no page background");
    double cu = dark ? sx / dark / ow : -1, cv = dark ? sy / dark / oh : -1;
    CHECK(dark > 20 && cu > 0.04 && cu < 0.22 && cv > 0.04 && cv < 0.22, "free shape: a mark near the top-left corner stays top-left (not mirrored or rotated)");
    fs::path page = tmp / L"skew.jpg", dst = tmp / L"skew_out";
    fs::create_directories(dst);
    CLSID jpg;
    GetEncoder(L"image/jpeg", &jpg);
    bmp.Save(page.c_str(), &jpg, nullptr);
    bool saved = SaveCrop(page, s, dst);
    Bitmap o((dst / L"skew.jpg").c_str());
    CHECK(saved && o.GetLastStatus() == Ok && abs((int)o.GetWidth() - ow) <= 1 && abs((int)o.GetHeight() - oh) <= 1, "free shape: saving writes the straightened photo with the same name");
    Sel bad = s;
    bad.qx[1] = bad.qx[0]; bad.qy[1] = bad.qy[0]; bad.qx[2] = bad.qx[0]; bad.qy[2] = bad.qy[0];  // all corners on one line: no usable shape
    auto none = WarpQuad(bmp, bad);
    CHECK(!none || (none->GetWidth() <= 8000 && none->GetHeight() <= 8000), "free shape: degenerate corners do not crash");
}

static void TestState() {
    std::vector<Item> a = {
        Make(L"one.jpg", S_AUTO, true, true),
        Make(L"\u09AB\u09BE\u0987\u09B2 \u09E7.jpg", S_USER, false, true),  // a Bengali file name with a space
        Make(L"three.jpg", S_GUESS, false, true),
        Make(L"four.jpg", S_NONE, false, false),
    };
    a[0].sel = {0.125, 0.25, 0.5, 0.75, true};
    std::wstring text = SerializeState(L"C:/scans", L"C:/out", a);
    auto fresh = [&]() { std::vector<Item> v; for (auto& i : a) { Item n; n.path = i.path; v.push_back(n); } return v; };

    auto b = fresh();
    int n = ParseState(text, L"C:/out", b, [](const fs::path&, bool) { return true; });
    bool same = n == 3;
    for (size_t i = 0; i < a.size(); i++) same = same && b[i].src == a[i].src && b[i].saved == a[i].saved && b[i].sel.has == a[i].sel.has;
    same = same && fabs(b[0].sel.x0 - 0.125) < 1e-6 && fabs(b[0].sel.y1 - 0.75) < 1e-6;
    CHECK(same, "saved state comes back exactly: boxes, sources, exported marks, non-English file names");

    b = fresh();
    ParseState(text, L"C:/elsewhere", b, [](const fs::path&, bool) { return true; });
    CHECK(!b[0].saved && b[0].sel.has, "a different destination clears the exported marks but keeps the boxes");

    b = fresh();
    ParseState(text, L"C:/out", b, [](const fs::path&, bool) { return false; });
    CHECK(!b[0].saved && b[0].sel.has, "an exported file that was deleted loses its exported mark");

    Item q = Make(L"q.jpg", S_USER, false, true);  // a free shape survives a restart, rectangles stay rectangles
    ToQuad(q.sel);
    q.sel.qx[1] = 0.35; q.sel.qy[1] = 0.18; q.sel.qx[2] = 0.28; q.sel.qy[3] = 0.43;
    QuadBounds(q.sel);
    std::vector<Item> qa = {q}, qb(1);
    qb[0].path = q.path;
    ParseState(SerializeState(L"C:/scans", L"C:/out", qa), L"C:/out", qb, [](const fs::path&, bool) { return true; });
    bool qok = qb[0].sel.has && qb[0].sel.quad;
    for (int c = 0; c < 4 && qok; c++) qok = fabs(qb[0].sel.qx[c] - q.sel.qx[c]) < 1e-6 && fabs(qb[0].sel.qy[c] - q.sel.qy[c]) < 1e-6;
    CHECK(qok && fabs(qb[0].sel.x1 - 0.35) < 1e-6 && fabs(qb[0].sel.y1 - 0.43) < 1e-6, "saved state keeps a free shape's four corners and its bounding box");
    b = fresh();
    ParseState(text, L"C:/out", b, [](const fs::path&, bool) { return true; });
    CHECK(!b[0].sel.quad && !b[2].sel.quad, "older state lines without corners load as plain rectangles");

    b = fresh();
    std::wstring broken = text + L"garbage line without fields\n|||||\nmissing.jpg|1|0|0.1|0.1|0.2|0.2\n";
    CHECK(ParseState(broken, L"C:/out", b, [](const fs::path&, bool) { return true; }) == 3, "damaged or unknown lines are ignored");
}

static void TestNames(const fs::path& tmp) {
    std::vector<Item> a = {Make(L"one.jpg", S_AUTO, true, true), Make(L"two.jpg", S_AUTO, true, true)};
    a[0].nsel = {0.6, 0.8, 0.85, 0.83, true}; a[0].nsrc = S_GUESS;
    a[1].nsel = {0.1, 0.9, 0.35, 0.93, true}; a[1].nsrc = S_USER; a[1].nsaved = true;
    ToQuad(a[1].nsel); a[1].nsel.qx[1] = 0.36; QuadBounds(a[1].nsel);
    std::wstring text = SerializeState(L"C:/scans", L"C:/out", a);
    std::vector<Item> b(2); b[0].path = a[0].path; b[1].path = a[1].path;
    ParseState(text, L"C:/out", b, [](const fs::path&, bool) { return true; });
    bool ok = b[0].nsrc == S_GUESS && !b[0].nsaved && fabs(b[0].nsel.x0 - 0.6) < 1e-6 && b[1].nsrc == S_USER && b[1].nsaved && b[1].nsel.quad && fabs(b[1].nsel.qx[1] - 0.36) < 1e-6;
    ok = ok && b[0].src == S_AUTO && b[0].saved && b[0].sel.has && !b[0].sel.quad;  // the photo box is not disturbed
    CHECK(ok, "saved state keeps the name box next to the photo box (rectangle and free shape)");
    b = {Item(), Item()}; b[0].path = a[0].path; b[1].path = a[1].path;
    ParseState(text, L"C:/out", b, [](const fs::path&, bool n) { return !n; });
    CHECK(!b[1].nsaved && b[0].saved, "a name file that is gone loses its exported mark, the photo keeps its own");

    std::vector<Item> old = {Item()}; old[0].path = a[0].path;
    ParseState(std::wstring(L"C:/scans") + wchar_t(10) + L"dst=C:/out" + wchar_t(10) + L"one.jpg|1|0|0.100000|0.200000|0.300000|0.400000" + wchar_t(10), L"C:/out", old, [](const fs::path&, bool) { return true; });
    CHECK(old[0].sel.has && old[0].nsrc == S_NONE && !old[0].nsel.has, "a state line from an older version loads with no name box");

    g_namesOn = true;
    Item i = Make(L"x.jpg", S_USER, true, true);
    CHECK(NeedsCheck(i) && StatusOf(i) == ST_MISSING, "names on: an image without a name box still needs a check and is not done");
    i.nsel = {0.1, 0.8, 0.3, 0.84, true}; i.nsrc = S_GUESS;
    CHECK(StatusOf(i) == ST_REVIEW, "names on: a guessed name makes the image 'check'");
    i.nsrc = S_USER; i.nsaved = true;
    CHECK(!NeedsCheck(i) && StatusOf(i) == ST_DONE, "names on: confirmed and exported name + photo = done");
    g_namesOn = false;
    CHECK(!NeedsCheck(Make(L"y.jpg", S_USER, true, true)), "names off: only the photo box counts");

    fs::path page = tmp / L"name_page.jpg";
    MakePage(page, 100, 100, 200, 260);
    Bitmap bm(page.c_str());
    Sel s; double z = 0;
    std::vector<Sel> four;
    bool apart = FindNames(bm, four, z, 4) && four.size() == 4;
    for (size_t i = 0; i < four.size() && apart; i++) for (size_t j = i + 1; j < four.size(); j++)
        apart = apart && (fabs((four[i].x0 + four[i].x1 - four[j].x0 - four[j].x1) / 2) > 0.02 || fabs((four[i].y0 + four[i].y1 - four[j].y0 - four[j].y1) / 2) > 0.01);
    CHECK(apart, "name finder offers four different places");
    CHECK(FindName(bm, s, z) && fabs(s.x0 - four[0].x0) < 1e-9 && fabs(s.y0 - four[0].y0) < 1e-9, "the first of the four is the single best guess");
    CHECK(FindName(bm, s, z) && s.x0 >= 0 && s.x1 <= 1 && s.y0 >= 0.19 && s.y1 <= 1 && s.x1 - s.x0 > 0.05 && s.x1 - s.x0 < 0.6, "name finder returns a box inside the page");
}

static void TestFitName() {  // a drawn page: a line of "letters" with a narrower caption just under it
    const int W = 1280, H = 1800;
    std::vector<uint8_t> L((size_t)W * H, 240);
    auto block = [&](int x0, int y0, int x1, int y1) { for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) L[(size_t)y * W + x] = 20; };
    for (int x = 700; x < 1000; x += 40) { block(x, 1500, x + 32, 1506); block(x + 12, 1506, x + 18, 1540); }  // name: rows 1500..1540
    for (int x = 760; x < 940; x += 20) { block(x, 1556, x + 16, 1559); block(x + 6, 1559, x + 9, 1576); }                  // smaller printed caption under it
    block(660, 1508, 670, 1516); block(660, 1526, 670, 1534);                                                               // the ":" before the name
    Sel s; s.has = true; s.x0 = 650.0 / W; s.x1 = 1010.0 / W; s.y0 = 1490.0 / H; s.y1 = 1580.0 / H;            // the box covers both
    CHECK(FitName(L, W, H, s) && s.quad && s.y0 * H > 1485 && s.y0 * H <= 1500 && s.y1 * H >= 1540 && s.y1 * H < 1556, "free shape takes the name line and leaves the caption out");
    CHECK(s.x0 * W > 672 && s.x0 * W <= 700, "free shape leaves out the colon before the name");
}

static void TestCleanName() {  // a grey crop: writing in the middle, a rule above it, a cut-off label at the bottom edge
    Bitmap b(300, 100, PixelFormat32bppARGB);
    {
        Graphics g(&b);
        g.Clear(Color(255, 225, 225, 225));
        SolidBrush ink(Color(255, 30, 30, 30)), faint(Color(255, 180, 180, 180));
        g.FillRectangle(&ink, 0, 8, 300, 2);     // rule
        g.FillRectangle(&ink, 40, 45, 200, 8);   // writing
        g.FillRectangle(&ink, 170, 80, 5, 5);    // a dot well below it
        g.FillRectangle(&faint, 250, 50, 20, 4); // a faint stroke
        g.FillRectangle(&ink, 80, 90, 60, 10);   // label cut by the edge
        g.FillRectangle(&ink, 200, 56, 6, 44);   // a vowel sign hanging from the writing down to the edge
    }
    CleanName(b);
    auto at = [&](int x, int y) { Color c; b.GetPixel(x, y, &c); return (int)c.GetR(); };
    CHECK(at(100, 48) < 60 && at(172, 82) < 60 && at(260, 51) < 230, "cleaning a name crop keeps the writing, its dot and faint strokes");
    CHECK(at(202, 90) < 60, "cleaning a name crop keeps a sign that hangs from the writing to the edge");
    CHECK(at(100, 9) == 255 && at(100, 95) == 255 && at(20, 60) == 255, "cleaning a name crop whitens the rule, the cut-off label and the paper");
}

static void TestEraseLabel() {  // the printed label drawn on paper, with a pen stroke running straight down through it
    Bitmap b(400, 120, PixelFormat32bppARGB);
    {
        Graphics g(&b);
        g.Clear(Color(255, 225, 225, 225));
    }
    for (int y = 0; y < kLabel0H; y++)
        for (int x = 0; x < kLabel0W; x++) { int v = 225 - kLabel0[y * kLabel0W + x] * 195 / 255; b.SetPixel(150 + x, 60 + y, Color(255, v, v, v)); }
    auto dark = [&](int x0, int y0, int x1, int y1) { int n = 0; Color c; for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) { b.GetPixel(x, y, &c); n += c.GetR() < 130; } return n; };
    const int before = dark(150, 60, 150 + kLabel0W, 60 + kLabel0H);
    {
        Graphics g(&b);
        SolidBrush ink(Color(255, 30, 30, 30));
        g.FillRectangle(&ink, 190, 30, 4, 75);
    }
    CHECK(EraseLabel(b, 1.0), "the printed label is found");
    CHECK(before > 100 && dark(150, 60, 185, 60 + kLabel0H) + dark(200, 60, 150 + kLabel0W, 60 + kLabel0H) < before / 20, "the printed label is painted out");
    int rows = 0;
    Color c;
    for (int y = 30; y < 105; y++) { b.GetPixel(192, y, &c); rows += c.GetR() < 130; }
    CHECK(rows == 75, "a pen stroke crossing the label keeps every row");
    Bitmap tail(400, 120, PixelFormat32bppARGB), plain(400, 120, PixelFormat32bppARGB);
    {
        Graphics g(&tail), h(&plain);
        g.Clear(Color(255, 225, 225, 225)); h.Clear(Color(255, 225, 225, 225));
        SolidBrush ink(Color(255, 30, 30, 30));
        for (int y = 0; y < kLabel0H; y++)
            for (int x = 0; x < kLabel0W; x++) { int v = 225 - kLabel0[y * kLabel0W + x] * 195 / 255; tail.SetPixel(150 + x, 60 + y, Color(255, v, v, v)); }
        g.FillRectangle(&ink, 190, 30, 4, 40);                                                                  // stops inside the label
        for (int x = 0; x < 12; x++) h.FillRectangle(&ink, 40 + x * 26, 40 + (x % 3) * 9, 18, 5);               // handwriting only
    }
    CHECK(EraseLabel(tail, 1.0), "the label is found under a pen tail");
    int lost = 0;
    for (int y = 30; y < 70; y++) {
        const bool onPrint = y >= 60 && kLabel0[(y - 60) * kLabel0W + 42] > 64;
        tail.GetPixel(192, y, &c);
        if (onPrint) break;  // past the print the tail may be lost: it cannot be told from the letter under it
        lost += c.GetR() >= 130;
    }
    CHECK(lost == 0, "a pen tail that dips into the label stays down to the print");
    CHECK(!EraseLabel(plain, 1.0), "nothing is erased where there is no label");
}

static void TestAtomicWrite(const fs::path& tmp) {
    fs::path f = tmp / L"state.txt";
    std::wstring first = L"first \u09AB\u09BE\u0987\u09B2", second = L"second";
    bool ok = WriteTextAtomic(f, first) && ReadText(f) == first;
    ok = ok && WriteTextAtomic(f, second) && ReadText(f) == second;
    std::error_code ec;
    CHECK(ok && !fs::exists(fs::path(f.wstring() + L".tmp"), ec), "atomic write replaces the file and leaves no temp file behind");
}

int main(int argc, char** argv) {
    GdiplusStartupInput gi;
    ULONG_PTR tok;
    GdiplusStartup(&tok, &gi, nullptr);
    {
        if (argc > 2 && !strcmp(argv[1], "name")) {  // name mode: print where the name box goes on every page of a folder
            for (auto& e : fs::directory_iterator(fs::u8path(argv[2]))) {
                if (!e.is_regular_file() || !IsImage(e.path())) continue;
                Bitmap b(e.path().c_str());
                Sel s; double z = 0;
                if (b.GetLastStatus() == Ok && FindName(b, s, z)) printf("%s %.4f %.4f %.4f %.4f %.2f\n", e.path().filename().string().c_str(), s.x0, s.y0, s.x1, s.y1, z);
            }
        } else if (argc > 4 && !strcmp(argv[1], "fit")) {  // fit mode: fit <marks> <source> <output>; marks are "file x0 y0 x1 y1" rough name boxes
            FILE* f = fopen(argv[2], "r");
            char name[260]; double x0, y0, x1, y1;
            fs::create_directories(fs::u8path(argv[4]));
            while (f && fscanf(f, "%259s %lf %lf %lf %lf", name, &x0, &y0, &x1, &y1) == 5) {
                auto p = fs::u8path(argv[3]) / fs::u8path(name);
                Bitmap b(p.c_str());
                std::vector<uint8_t> grey;
                if (b.GetLastStatus() != Ok) { printf("%s unreadable\n", name); continue; }
                const int gw = 1280, gh = (int)(1280.0 * b.GetHeight() / b.GetWidth() + .5);
                Sel s; s.has = true; s.x0 = x0; s.y0 = y0; s.x1 = x1; s.y1 = y1;
                bool fit = GreyPage(b, gw, gh, grey) && FitName(grey, gw, gh, s);
                if (fit) {  // keep the fit only if it stayed on the marked line and did not swallow a neighbour
                    const double side = std::hypot((s.qx[3] - s.qx[0]) * gw, (s.qy[3] - s.qy[0]) * gh) / gh;
                    fit = std::fabs((s.y0 + s.y1 - y0 - y1) / 2) < .012 && side < 1.9 * (y1 - y0) && s.x1 - s.x0 > .7 * (x1 - x0) && s.x1 - s.x0 < 1.35 * (x1 - x0);
                }
                if (!fit) { s = Sel(); s.has = true; s.x0 = x0; s.y0 = y0; s.x1 = x1; s.y1 = y1; }
                if (!s.quad) { s.qx[0] = s.qx[3] = s.x0; s.qx[1] = s.qx[2] = s.x1; s.qy[0] = s.qy[1] = s.y0; s.qy[2] = s.qy[3] = s.y1; }
                printf("%s %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %d\n", name, (int)fit, s.qx[0], s.qy[0], s.qx[1], s.qy[1], s.qx[2], s.qy[2], s.qx[3], s.qy[3], (int)SaveCrop(p, s, fs::u8path(argv[4])));
            }
            if (f) fclose(f);
        } else if (argc > 4 && !strcmp(argv[1], "clean")) {  // clean mode: clean <fit output> <source> <output>; name crops from saved shapes
            FILE* f = fopen(argv[2], "r");
            char name[260]; int fit, saved; Sel s; s.has = s.quad = true;
            fs::create_directories(fs::u8path(argv[4]));
            while (f && fscanf(f, "%259s %d %lf %lf %lf %lf %lf %lf %lf %lf %d", name, &fit, &s.qx[0], &s.qy[0], &s.qx[1], &s.qy[1], &s.qx[2], &s.qy[2], &s.qx[3], &s.qy[3], &saved) == 11)
                if (!SaveCrop(fs::u8path(argv[3]) / fs::u8path(name), s, fs::u8path(argv[4]), argc < 6)) printf("%s failed\n", name);
            if (f) fclose(f);
        } else if (argc > 3 && !strcmp(argv[1], "crops")) {  // crops mode: crops <source> <output>, photo\ and sign\ as the app writes them
            Job j;
            for (auto& e : fs::directory_iterator(fs::u8path(argv[2]))) if (e.is_regular_file() && IsImage(e.path())) j.paths.push_back(e.path());
            std::sort(j.paths.begin(), j.paths.end());
            j.todo.assign(j.paths.size(), 1);
            j.ntodo = j.todo;
            RunDetect(j);
            RunDetectNames(j);
            j.dst = fs::u8path(argv[3]) / L"photo"; j.ndst = fs::u8path(argv[3]) / L"sign";
            fs::create_directories(j.dst); fs::create_directories(j.ndst);
            for (size_t i = 0; i < j.paths.size(); i++) { j.todo[i] = j.sel[i].has; j.ntodo[i] = j.nsel[i].has; }
            RunSave(j);
            int photos = 0, names = 0, fitted = 0;
            for (size_t i = 0; i < j.paths.size(); i++) { photos += j.done[i]; names += j.ndone[i]; fitted += j.nsel[i].quad; }
            printf("%d pages: %d photos, %d names saved (%d names fitted as a free shape)\n", (int)j.paths.size(), photos, names, fitted);
        } else if (argc > 1) {  // folder mode: report what auto-detect does, for tuning on real scans
            Job j;
            for (auto& e : fs::directory_iterator(fs::u8path(argv[1]))) if (e.is_regular_file() && IsImage(e.path())) j.paths.push_back(e.path());
            std::sort(j.paths.begin(), j.paths.end());
            j.todo.assign(j.paths.size(), 1);
            RunDetect(j);
            int c[3] = {0, 0, 0};
            const char* nm[3] = {"none", "auto", "guess"};
            for (size_t i = 0; i < j.paths.size(); i++) {
                c[(int)j.src[i]]++;
                const Sel& s = j.sel[i];
                printf("%s %s %.3f %.3f %.3f %.3f\n", j.paths[i].filename().string().c_str(), nm[(int)j.src[i]], s.x0, s.y0, s.x1, s.y1);
            }
            printf("TOTAL %d AUTO %d GUESS %d NONE %d\n", (int)j.paths.size(), c[1], c[2], c[0]);
        } else {
            wchar_t base[MAX_PATH];
            GetTempPathW(MAX_PATH, base);
            fs::path tmp = fs::path(base) / L"photocrop_tests";
            std::error_code ec;
            fs::remove_all(tmp, ec);
            fs::create_directories(tmp);
            TestFit();
        TestExportSet();
            TestStatus();
            TestState();
            TestWarp(tmp);
            TestFitName();
            TestCleanName();
            TestEraseLabel();
            TestAtomicWrite(tmp);
            TestNames(tmp);
            TestDetection(tmp);
            fs::remove_all(tmp, ec);
            printf("\n%d of %d checks passed\n", g_run - g_fail, g_run);
        }
    }
    GdiplusShutdown(tok);
    return g_fail ? 1 : 0;
}
