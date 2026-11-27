// Draws the controller layout diagrams (controls_en.png, controls_ru.png): Cybertronian dark-slate cards,
// callout arrows over a clean Quest 3 Touch Plus render, and a 3-column quick reference bar at the bottom.
// Built and run by build_installer.bat.
// Usage: ControlsImage.exe <output folder> <controllers photo>
using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.Drawing.Text;
using System.IO;

static class ControlsImage
{
    const int W = 1920, H = 1180;
    static readonly Color PanelBg = Color.FromArgb(24, 31, 44);
    static readonly Color PanelBorder = Color.FromArgb(50, 68, 92);
    static readonly Color Text1 = Color.FromArgb(242, 246, 252);
    static readonly Color Text2 = Color.FromArgb(176, 190, 210);
    static readonly Color LeftC = Color.FromArgb(56, 212, 255);    // Cybertronian cyan
    static readonly Color RightC = Color.FromArgb(255, 162, 64);   // Energon amber
    static readonly Color AccC = Color.FromArgb(110, 232, 200);    // Mint accent for bottom cards

    // Cropped region of controllers_photo.png (1376x768) containing both controllers cleanly centered
    static readonly RectangleF Src = new RectangleF(310, 85, 756, 610);
    const float Scale = 1.15f, DstX = 526, DstY = 122;

    class Callout {
        public string Title, Desc;
        public PointF Target;
        public PointF[] CustomKnee;   // optional intermediate points between card anchor and arrow tip
        public Callout(string t, string d, PointF p, params PointF[] knees) {
            Title = t; Desc = d; Target = p; CustomKnee = knees;
        }
    }

    static PointF M(float x, float y)
    {
        return new PointF(DstX + (x - Src.X) * Scale, DstY + (y - Src.Y) * Scale);
    }

    static GraphicsPath RoundedRect(RectangleF r, float rad)
    {
        var gp = new GraphicsPath();
        float d = rad * 2f;
        gp.AddArc(r.X, r.Y, d, d, 180, 90);
        gp.AddArc(r.Right - d, r.Y, d, d, 270, 90);
        gp.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
        gp.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
        gp.CloseFigure();
        return gp;
    }

    static void Main(string[] args)
    {
        string dir = args[0];
        Directory.CreateDirectory(dir);
        using (var photo = new Bitmap(args[1])) {
            Color bg = photo.GetPixel(8, 8);
            Draw(Path.Combine(dir, "controls_en.png"), photo, bg, false);
            Draw(Path.Combine(dir, "controls_ru.png"), photo, bg, true);
        }
    }

    static void Draw(string file, Image photo, Color bg, bool ru)
    {
        Func<string, string, string> T = (en, r) => ru ? r : en;
        using (var bmp = new Bitmap(W, H))
        using (var g = Graphics.FromImage(bmp)) {
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = TextRenderingHint.AntiAliasGridFit;
            g.InterpolationMode = InterpolationMode.HighQualityBicubic;
            g.PixelOffsetMode = PixelOffsetMode.HighQuality;
            g.Clear(bg);

            // Draw controller render seamlessly centered (feathered alpha edge into bg)
            RectangleF dstRect = new RectangleF(DstX, DstY, Src.Width * Scale, Src.Height * Scale);
            g.DrawImage(photo, dstRect, Src, GraphicsUnit.Pixel);

            // Subtle header accent bar & titles
            using (var ft = new Font("Segoe UI", 34, FontStyle.Bold, GraphicsUnit.Pixel))
            using (var fs = new Font("Segoe UI", 18, FontStyle.Regular, GraphicsUnit.Pixel))
            using (var b1 = new SolidBrush(Text1))
            using (var b2 = new SolidBrush(Text2))
            using (var accPen = new Pen(LeftC, 3)) {
                g.DrawLine(accPen, 36, 30, 36, 94);
                g.DrawString(
                    T("Transformers: Fall of Cybertron VR  \u2014  Controls & Bindings",
                      "Transformers: Fall of Cybertron VR  \u2014  \u0423\u043f\u0440\u0430\u0432\u043b\u0435\u043d\u0438\u0435 \u0438 \u0431\u0438\u043d\u0434\u044b"),
                    ft, b1, 52, 24);
                g.DrawString(
                    T("Shown on Meta Quest 3 Touch Plus controllers (Rift / Valve Index / Pico / WMR work identically). Supports Campaign, Escalation & Boss Mode 1v4.",
                      "\u041f\u043e\u043a\u0430\u0437\u0430\u043d\u043e \u043d\u0430 Meta Quest 3 Touch Plus (Index, Rift, Pico, WMR \u0440\u0430\u0431\u043e\u0442\u0430\u044e\u0442 \u0430\u043d\u0430\u043b\u043e\u0433\u0438\u0447\u043d\u043e). \u041f\u043e\u0434\u0434\u0435\u0440\u0436\u043a\u0430 \u041a\u0430\u043c\u043f\u0430\u043d\u0438\u0438, Escalation \u0438 \u0411\u043e\u0441\u0441 1v4."),
                    fs, b2, 54, 70);
            }

            // Left controller callouts (6 cards on left column, x = 36..492)
            var left = new[] {
                new Callout(
                    "Y",
                    T("Interact / descend / cancel Bruticus Slam.\nHold: left wheel (vehicles) / skip cutscene.",
                      "\u0414\u0435\u0439\u0441\u0442\u0432\u0438\u0435 / \u0441\u043f\u0443\u0441\u043a / \u043e\u0442\u043c\u0435\u043d\u0430 Slam.\n\u0414\u0435\u0440\u0436\u0430\u0442\u044c: \u043a\u043e\u043b\u0435\u0441\u043e (\u0442\u0440\u0430\u043d\u0441\u043f.) / \u043f\u0440\u043e\u043f\u0443\u0441\u043a \u0441\u0446\u0435\u043d\u044b."),
                    M(518, 222), M(518, 128)),
                new Callout(
                    T("Left Stick (L3)", "\u041b\u0435\u0432\u044b\u0439 \u0441\u0442\u0438\u043a (L3)"),
                    T("Move (head or hand direction).\nClick L3: Transform (Vehicle / T-Rex) | Recenter menu.",
                      "\u0425\u043e\u0434\u044c\u0431\u0430 (\u043a\u0443\u0434\u0430 \u0433\u043e\u043b\u043e\u0432\u0430/\u0440\u0443\u043a\u0430).\n\u041d\u0430\u0436\u0430\u0442\u0438\u0435 L3: \u0442\u0440\u0430\u043d\u0441\u0444\u043e\u0440\u043c\u0430\u0446\u0438\u044f | \u0446\u0435\u043d\u0442\u0440 \u043c\u0435\u043d\u044e."),
                    M(430, 212)),
                new Callout(
                    T("Menu", "\u041c\u0435\u043d\u044e (\u2261)"),
                    T("Tap: Pause | Hold 0.6s: Back / Focus.\n+A: VR Settings & Online | +B: Grip / Seat Calibration.",
                      "\u041a\u043e\u0440\u043e\u0442\u043a\u043e: \u043f\u0430\u0443\u0437\u0430 | \u0414\u0435\u0440\u0436\u0430\u0442\u044c: \u043d\u0430\u0437\u0430\u0434.\n+A: \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 VR \u0438 \u041e\u043d\u043b\u0430\u0439\u043d | +B: \u043a\u0430\u043b\u0438\u0431\u0440\u043e\u0432\u043a\u0430."),
                    M(400, 294)),
                new Callout(
                    "X",
                    T("Use / Reload / Pick up weapon.\nDismount turret.",
                      "\u0418\u0441\u043f\u043e\u043b\u044c\u0437\u043e\u0432\u0430\u0442\u044c / \u043f\u0435\u0440\u0435\u0437\u0430\u0440\u044f\u0434\u043a\u0430 / \u043f\u043e\u0434\u043e\u0431\u0440\u0430\u0442\u044c.\n\u0421\u043b\u0435\u0437\u0442\u044c \u0441 \u0442\u0443\u0440\u0435\u043b\u0438."),
                    M(472, 272), M(472, 345)),
                new Callout(
                    T("Left Grip", "\u041b\u0435\u0432\u044b\u0439 \u0433\u0440\u0438\u043f"),
                    T("Foregrip / Climb walls / Belt T.E.C.H. & Hip Strike.\nGiants: Grab & throw enemies/debris | Pull | Use.",
                      "\u0426\u0435\u0432\u044c\u0451 / \u043b\u0430\u0437\u0430\u043d\u0438\u0435 / \u043f\u043e\u044f\u0441 T.E.C.H. \u0438 \u0431\u0435\u0434\u0440\u043e.\n\u0413\u0438\u0433\u0430\u043d\u0442\u044b: \u0437\u0430\u0445\u0432\u0430\u0442 \u0432\u0440\u0430\u0433\u043e\u0432/\u0431\u043e\u0447\u0435\u043a | \u043f\u0440\u0438\u0442\u044f\u0433\u0438\u0432\u0430\u043d\u0438\u0435."),
                    M(498, 434)),
                new Callout(
                    T("Left Trigger (LT)", "\u041b\u0435\u0432\u044b\u0439 \u043a\u0443\u0440\u043e\u043a (LT)"),
                    T("Fine aim (ADS) / Vehicle Boost / Arm T.E.C.H.\nBlock (Grimlock & Bruticus shield) / Call strike.",
                      "\u0422\u043e\u0447\u043d\u044b\u0439 \u043f\u0440\u0438\u0446\u0435\u043b / \u0444\u043e\u0440\u0441\u0430\u0436 / \u0432\u0437\u0432\u043e\u0434 T.E.C.H.\n\u0411\u043b\u043e\u043a (\u0449\u0438\u0442 \u0413\u0440\u0438\u043c\u043b\u043e\u043a\u0430/\u0411\u0440\u0443\u0442\u0438\u043a\u0443\u0441\u0430) / \u043e\u0440\u0431. \u0443\u0434\u0430\u0440."),
                    M(638, 275), M(638, 690)),
            };

            // Right controller callouts (5 cards on right column, x = 1428..1884)
            var right = new[] {
                new Callout(
                    "B",
                    T("Tap: Main ability / Ground-Slam aim / Execution.\nHold 0.35s: Holo Weapon Glove / Wheel.",
                      "\u041a\u043e\u0440\u043e\u0442\u043a\u043e: \u0430\u0431\u0438\u043b\u043a\u0430 / Slam / \u0434\u043e\u0431\u0438\u0432\u0430\u043d\u0438\u0435.\n\u0414\u0435\u0440\u0436\u0430\u0442\u044c: \u043f\u0435\u0440\u0447\u0430\u0442\u043a\u0430 / \u043a\u043e\u043b\u0435\u0441\u043e \u043e\u0440\u0443\u0436\u0438\u044f."),
                    M(856, 222), M(856, 128)),
                new Callout(
                    T("Right Stick (R3)", "\u041f\u0440\u0430\u0432\u044b\u0439 \u0441\u0442\u0438\u043a (R3)"),
                    T("Turn | Up/Down: Smooth Crouch (foot) / Weapons (car).\nClick R3: Dash / Heavy Stomp-Kick (Giants).",
                      "\u041f\u043e\u0432\u043e\u0440\u043e\u0442 | \u0412\u0432\u0435\u0440\u0445/\u0432\u043d\u0438\u0437: \u043f\u0440\u0438\u0441\u0435\u0434 / \u043e\u0440\u0443\u0436\u0438\u0435 (\u0430\u0432\u0442\u043e).\n\u041d\u0430\u0436\u0430\u0442\u0438\u0435 R3: \u0440\u044b\u0432\u043e\u043a / \u043f\u0438\u043d\u043e\u043a (\u0413\u0440\u0438\u043c\u043b\u043e\u043a/\u0411\u0440\u0443\u0442\u0438\u043a\u0443\u0441)."),
                    M(946, 212)),
                new Callout(
                    "A",
                    T("Jump / Jet Hover.\nConfirm selection in VR Menu.",
                      "\u041f\u0440\u044b\u0436\u043e\u043a / \u043f\u0430\u0440\u0435\u043d\u0438\u0435.\n\u041f\u043e\u0434\u0442\u0432\u0435\u0440\u0436\u0434\u0435\u043d\u0438\u0435 \u0432 \u043c\u0435\u043d\u044e VR."),
                    M(904, 272), M(904, 345)),
                new Callout(
                    T("Right Grip", "\u041f\u0440\u0430\u0432\u044b\u0439 \u0433\u0440\u0438\u043f"),
                    T("Empty hand: Grab & throw enemies/props, Pull, Turret, X.\nSword / T-Rex: Slash / Bite | Bruticus: Raise arm = Shield.",
                      "\u041f\u0443\u0441\u0442\u0430\u044f \u0440\u0443\u043a\u0430: \u0437\u0430\u0445\u0432\u0430\u0442/\u0431\u0440\u043e\u0441\u043e\u043a, \u0442\u0443\u0440\u0435\u043b\u044c, \u043f\u0440\u0438\u0442\u044f\u0433\u0438\u0432\u0430\u043d\u0438\u0435.\n\u041c\u0435\u0447 / T-Rex: \u0443\u0434\u0430\u0440 / \u0443\u043a\u0443\u0441 | \u0411\u0440\u0443\u0442\u0438\u043a\u0443\u0441: \u0449\u0438\u0442-\u0440\u043e\u0442\u043e\u0440."),
                    M(878, 434)),
                new Callout(
                    T("Right Trigger (RT)", "\u041f\u0440\u0430\u0432\u044b\u0439 \u043a\u0443\u0440\u043e\u043a (RT)"),
                    T("Fire (controller aim) | Menu Laser Click.\nConfirm Ground-Slam (Bruticus) | Stomp-Kick (Grimlock).",
                      "\u041e\u0433\u043e\u043d\u044c (\u043f\u043e \u043b\u0443\u0447\u0443) | \u041a\u043b\u0438\u043a \u043b\u0430\u0437\u0435\u0440\u043e\u043c \u0432 \u043c\u0435\u043d\u044e.\n\u041f\u043e\u0434\u0442\u0432\u0435\u0440\u0434\u0438\u0442\u044c Ground-Slam (\u0411\u0440\u0443\u0442.) | \u041f\u0438\u043d\u043e\u043a (\u0413\u0440\u0438\u043c\u043b.)."),
                    M(738, 275), M(738, 690)),
            };

            DrawColumn(g, left, LeftC, false, 114, 116);
            DrawColumn(g, right, RightC, true, 120, 140);
            DrawBottomCards(g, ru);

            bmp.Save(file, ImageFormat.Png);
        }
    }

    static void DrawColumn(Graphics g, Callout[] items, Color col, bool right, float topY, float stepY)
    {
        const float boxW = 456;
        float boxH = stepY - 12;
        float x = right ? W - 36 - boxW : 36;

        using (var ft = new Font("Segoe UI", 21, FontStyle.Bold, GraphicsUnit.Pixel))
        using (var fd = new Font("Segoe UI", 16, FontStyle.Regular, GraphicsUnit.Pixel))
        using (var cardBrush = new SolidBrush(PanelBg))
        using (var borderPen = new Pen(PanelBorder, 1.5f))
        using (var accBrush = new SolidBrush(col))
        using (var bodyBrush = new SolidBrush(Text1))
        using (var darkPen = new Pen(Color.FromArgb(200, 10, 14, 22), 7))
        using (var linePen = new Pen(col, 3))
        using (var arrowPen = new Pen(col, 3)) {
            arrowPen.CustomEndCap = new AdjustableArrowCap(5, 6);
            darkPen.StartCap = darkPen.EndCap = LineCap.Round;
            linePen.StartCap = linePen.EndCap = LineCap.Round;

            for (int i = 0; i < items.Length; i++) {
                float y = topY + i * stepY;
                var card = new RectangleF(x, y, boxW, boxH);
                using (var gp = RoundedRect(card, 10)) {
                    g.FillPath(cardBrush, gp);
                    g.DrawPath(borderPen, gp);
                }
                // Side accent stripe on inner edge facing the controllers
                float barX = right ? x + 2 : x + boxW - 6;
                using (var barGp = RoundedRect(new RectangleF(barX, y + 8, 4, boxH - 16), 2))
                    g.FillPath(accBrush, barGp);

                var tx = x + 16;
                var tw = boxW - 32;
                g.DrawString(items[i].Title, ft, accBrush, new RectangleF(tx, y + 10, tw, 28));
                g.DrawString(items[i].Desc, fd, bodyBrush, new RectangleF(tx, y + 40, tw, boxH - 46));

                // Route leader arrow cleanly from inner card edge to target button
                PointF anchor = new PointF(right ? x - 2 : x + boxW + 2, y + boxH * 0.5f);
                PointF t = items[i].Target;
                var pts = new System.Collections.Generic.List<PointF> { anchor };
                if (items[i].CustomKnee != null && items[i].CustomKnee.Length > 0) {
                    // Connect horizontally to first knee X or keep clean orthogonal/angled bend
                    PointF k0 = items[i].CustomKnee[0];
                    if (Math.Abs(k0.Y - anchor.Y) > 6 && Math.Abs(k0.X - anchor.X) > 30) {
                        pts.Add(new PointF(anchor.X + (right ? -28 : 28), anchor.Y));
                    }
                    pts.AddRange(items[i].CustomKnee);
                } else {
                    pts.Add(new PointF(anchor.X + (right ? -34 : 34), anchor.Y));
                }
                PointF prev = pts[pts.Count - 1];
                float dx = t.X - prev.X, dy = t.Y - prev.Y, len = (float)Math.Sqrt(dx * dx + dy * dy);
                float backoff = 20f;
                PointF end = (len > backoff + 4f) ? new PointF(t.X - dx / len * backoff, t.Y - dy / len * backoff) : t;
                pts.Add(end);

                PointF[] arr = pts.ToArray();
                g.DrawLines(darkPen, arr);
                if (arr.Length > 2) {
                    var bodyPts = new PointF[arr.Length - 1];
                    Array.Copy(arr, bodyPts, arr.Length - 1);
                    g.DrawLines(linePen, bodyPts);
                }
                g.DrawLine(arrowPen, arr[arr.Length - 2], arr[arr.Length - 1]);
                g.FillEllipse(accBrush, anchor.X - 5, anchor.Y - 5, 10, 10);
            }
        }
    }

    static void DrawBottomCards(Graphics g, bool ru)
    {
        Func<string, string, string> T = (en, r) => ru ? r : en;
        string[] titles = {
            T("Physical Gestures & Weapons", "\u0416\u0435\u0441\u0442\u044b \u0438 \u0432\u0437\u0430\u0438\u043c\u043e\u0434\u0435\u0439\u0441\u0442\u0432\u0438\u044f"),
            T("Grimlock, Bruticus & Vehicles", "\u0413\u0440\u0438\u043c\u043b\u043e\u043a, \u0411\u0440\u0443\u0442\u0438\u043a\u0443\u0441 \u0438 \u0442\u0440\u0430\u043d\u0441\u043f\u043e\u0440\u0442"),
            T("Menus, Calibration & Crossplay MP", "\u041c\u0435\u043d\u044e, \u043a\u0430\u043b\u0438\u0431\u0440\u043e\u0432\u043a\u0430 \u0438 \u043c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440"),
        };
        string[] bodies = {
            T("\u2022 Punch: Swing left (or empty right) hand forward for melee.\n" +
              "\u2022 Physical ADS: Raise two-handed gun to eyes (auto LT zoom).\n" +
              "\u2022 T.E.C.H. & Designator: Left grip at belt pockets / left hip.\n" +
              "\u2022 Climb / Pull / Mount: Grip ledges, pull pickups, mount turrets.",
              "\u2022 \u0423\u0434\u0430\u0440: \u0432\u0437\u043c\u0430\u0445 \u043b\u0435\u0432\u043e\u0439 (\u0438\u043b\u0438 \u043f\u0443\u0441\u0442\u043e\u0439 \u043f\u0440\u0430\u0432\u043e\u0439) \u0440\u0443\u043a\u043e\u0439 \u0432 \u0431\u043b\u0438\u0436\u043d\u0435\u043c \u0431\u043e\u044e.\n" +
              "\u2022 Physical ADS: \u043f\u043e\u0434\u043d\u0438\u043c\u0438\u0442\u0435 \u043e\u0440\u0443\u0436\u0438\u0435 \u0434\u0432\u0443\u043c\u044f \u0440\u0443\u043a\u0430\u043c\u0438 \u043a \u0433\u043b\u0430\u0437\u0430\u043c.\n" +
              "\u2022 T.E.C.H. \u0438 \u0446\u0435\u043b\u0435\u0443\u043a\u0430\u0437\u0430\u0442\u0435\u043b\u044c: \u043b\u0435\u0432\u044b\u0439 \u0433\u0440\u0438\u043f \u0443 \u043a\u0430\u0440\u043c\u0430\u043d\u043e\u0432 \u043f\u043e\u044f\u0441\u0430 / \u043b\u0435\u0432\u043e\u0433\u043e \u0431\u0435\u0434\u0440\u0430.\n" +
              "\u2022 \u041b\u0430\u0437\u0430\u043d\u0438\u0435 / \u043f\u0440\u0438\u0442\u044f\u0433\u0438\u0432\u0430\u043d\u0438\u0435 / \u0442\u0443\u0440\u0435\u043b\u0438: \u0433\u0440\u0438\u043f\u043e\u043c \u0437\u0430 \u0443\u0441\u0442\u0443\u043f\u044b \u0438 \u043f\u0440\u0435\u0434\u043c\u0435\u0442\u044b."),
            T("\u2022 Dual Giant Grab: Grab & throw enemies/barrels in BOTH hands.\n" +
              "\u2022 Grimlock Sword: Slash, thrust to impale, club others, B to finish.\n" +
              "\u2022 Immersive Vehicle: Head-tilted cockpit pitch/roll + RT Boost.\n" +
              "\u2022 Transform Gesture: Spread both grips outward to transform.",
              "\u2022 \u0414\u0432\u043e\u0439\u043d\u043e\u0439 \u0437\u0430\u0445\u0432\u0430\u0442: \u0431\u0435\u0440\u0438\u0442\u0435 \u0432\u0440\u0430\u0433\u043e\u0432/\u0431\u043e\u0447\u043a\u0438 \u043e\u0431\u0435\u0438\u043c\u0438 \u0440\u0443\u043a\u0430\u043c\u0438 \u0438 \u0431\u0440\u043e\u0441\u0430\u0439\u0442\u0435.\n" +
              "\u2022 \u041c\u0435\u0447 \u0413\u0440\u0438\u043c\u043b\u043e\u043a\u0430: \u0440\u0443\u0431\u0438\u0442\u0435, \u043d\u0430\u0441\u0430\u0436\u0438\u0432\u0430\u0439\u0442\u0435 \u0443\u043a\u043e\u043b\u043e\u043c, B \u2014 \u0434\u043e\u0431\u0438\u0432\u0430\u043d\u0438\u0435.\n" +
              "\u2022 \u0418\u043c\u043c\u0435\u0440\u0441\u0438\u0432\u043d\u044b\u0439 \u0442\u0440\u0430\u043d\u0441\u043f\u043e\u0440\u0442: \u043d\u0430\u043a\u043b\u043e\u043d \u043a\u0430\u043c\u0435\u0440\u044b \u043f\u043e \u043a\u0443\u0437\u043e\u0432\u0443 \u0438 \u043f\u0438\u043a\u0438\u0440\u043e\u0432\u0430\u043d\u0438\u044e.\n" +
              "\u2022 \u0422\u0440\u0430\u043d\u0441\u0444\u043e\u0440\u043c\u0430\u0446\u0438\u044f \u0436\u0435\u0441\u0442\u043e\u043c: \u0440\u0430\u0437\u0432\u0435\u0434\u0438\u0442\u0435 \u043e\u0431\u0430 \u0433\u0440\u0438\u043f\u0430 \u0432 \u0441\u0442\u043e\u0440\u043e\u043d\u044b."),
            T("\u2022 Combos: Menu+A Settings | Menu+B Calib | Menu+LStick T.E.C.H.\n" +
              "\u2022 Weapon Wheel (Hold B): Point right hand at slot & release B.\n" +
              "\u2022 Menus / Store: Right trigger laser-clicks UI | L3 recenters.\n" +
              "\u2022 Multiplayer (VR Online tab / PC F9): Spacewar, LAN & Boss 1v4.",
              "\u2022 \u041a\u043e\u043c\u0431\u0438\u043d\u0430\u0446\u0438\u0438: Menu+A \u043d\u0430\u0441\u0442\u0440\u043e\u0439\u043a\u0438 | Menu+B \u043a\u0430\u043b\u0438\u0431\u0440. | Menu+L \u0433\u0440\u0430\u043d\u0430\u0442\u044b.\n" +
              "\u2022 \u041f\u0435\u0440\u0447\u0430\u0442\u043a\u0430 \u043e\u0440\u0443\u0436\u0438\u044f (\u0434\u0435\u0440\u0436. B): \u043d\u0430\u0432\u0435\u0434\u0438\u0442\u0435 \u043f\u0440\u0430\u0432\u0443\u044e \u0440\u0443\u043a\u0443 \u0438 \u043e\u0442\u043f\u0443\u0441\u0442\u0438\u0442\u0435.\n" +
              "\u2022 \u041c\u0435\u043d\u044e / Teletraan-1: \u043a\u0443\u0440\u043e\u043a = \u043b\u0430\u0437\u0435\u0440-\u043a\u043b\u0438\u043a | L3 \u2014 \u0446\u0435\u043d\u0442\u0440 \u044d\u043a\u0440\u0430\u043d\u0430.\n" +
              "\u2022 \u041c\u0443\u043b\u044c\u0442\u0438\u043f\u043b\u0435\u0435\u0440 (\u0432\u043a\u043b\u0430\u0434\u043a\u0430 \u041e\u043d\u043b\u0430\u0439\u043d / \u043d\u0430 \u041f\u041a F9): Spacewar, LAN, \u0411\u043e\u0441\u0441 1v4."),
        };

        float cardW = (W - 72 - 36) / 3f;
        float topY = 852, cardH = 300;
        Color[] accents = { LeftC, RightC, AccC };
        using (var ft = new Font("Segoe UI", 21, FontStyle.Bold, GraphicsUnit.Pixel))
        using (var fb = new Font("Segoe UI", 16, FontStyle.Regular, GraphicsUnit.Pixel))
        using (var bgBrush = new SolidBrush(PanelBg))
        using (var borderPen = new Pen(PanelBorder, 1.5f))
        using (var bodyBrush = new SolidBrush(Text1)) {
            for (int i = 0; i < 3; i++) {
                float x = 36 + i * (cardW + 18);
                using (var gp = RoundedRect(new RectangleF(x, topY, cardW, cardH), 10)) {
                    g.FillPath(bgBrush, gp);
                    g.DrawPath(borderPen, gp);
                }
                using (var ab = new SolidBrush(accents[i])) {
                    using (var bar = RoundedRect(new RectangleF(x + 14, topY + 12, cardW - 28, 3), 1.5f))
                        g.FillPath(ab, bar);
                    g.DrawString(titles[i], ft, ab, new RectangleF(x + 18, topY + 24, cardW - 36, 30));
                }
                g.DrawString(bodies[i], fb, bodyBrush, new RectangleF(x + 18, topY + 62, cardW - 36, cardH - 72));
            }
        }
    }
}
