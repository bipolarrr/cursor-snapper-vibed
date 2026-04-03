/*
 * Move Cursor - Edge Teleporter (Interactive + Tray)
 *
 * Teleports mouse cursor when it hits a configured screen edge.
 * Runs in system tray; console window toggles on tray icon click.
 *
 * Build (MSVC): cl /O2 /D_CRT_SECURE_NO_WARNINGS move_cursor.c user32.lib shell32.lib
 * Build (GCC):  gcc -O2 -mwindows -o move_cursor.exe move_cursor.c -luser32 -lshell32
 */

#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <process.h>

#ifdef _MSC_VER
#pragma comment(linker, "/SUBSYSTEM:WINDOWS /ENTRY:mainCRTStartup")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "shell32.lib")
#endif

#define MAX_MONITORS 16
#define MAX_RULES    64
#define COOLDOWN_DIST_SQ (50 * 50)

/* Tray icon messages & menu IDs */
#define WM_TRAYICON     (WM_APP + 1)
#define IDM_SHOWCONSOLE 2001
#define IDM_TOGGLE_HOOK 2002
#define IDM_QUIT        2003

/* ================================================================== */
/*  Types                                                              */
/* ================================================================== */

typedef enum { EDGE_LEFT, EDGE_RIGHT, EDGE_TOP, EDGE_BOTTOM, EDGE_NONE } Edge;

typedef struct {
    int    id;
    RECT   rect;
    char   device[32];
    char   adapter[128];
    char   name[128];
    int    width, height;
    int    refresh;
    int    orientation;
    BOOL   primary;
    HMONITOR hmon;
} MonitorInfo;

typedef struct {
    int  from_monitor;
    Edge from_edge;
    int  to_monitor;
    Edge to_edge;
} Rule;

/* ================================================================== */
/*  Globals                                                            */
/* ================================================================== */

static MonitorInfo g_monitors[MAX_MONITORS];
static int         g_monitor_count = 0;

static Rule g_rules[MAX_RULES];
static int  g_rule_count = 0;

static CRITICAL_SECTION g_rule_lock;

static HHOOK   g_hook = NULL;
static BOOL    g_hook_enabled = TRUE;
static BOOL    g_cooldown = FALSE;
static POINT   g_last_tp = {0, 0};

static DWORD   g_main_thread_id = 0;
static char    g_config_path[MAX_PATH] = {0};

/* Tray & console */
static HWND    g_tray_hwnd = NULL;
static NOTIFYICONDATAW g_nid = {0};
static BOOL    g_console_visible = FALSE;
static HWND    g_console_hwnd = NULL;

/* ================================================================== */
/*  String helpers                                                     */
/* ================================================================== */

static void str_lower(char *s) {
    for (; *s; ++s) *s = (char)tolower((unsigned char)*s);
}

static void str_trim(char *s) {
    char *end = s + strlen(s) - 1;
    while (end >= s && isspace((unsigned char)*end)) *end-- = '\0';
    char *start = s;
    while (*start && isspace((unsigned char)*start)) ++start;
    if (start != s) memmove(s, start, strlen(start) + 1);
}

static Edge parse_edge(const char *s) {
    char buf[32];
    strncpy(buf, s, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    str_lower(buf);
    str_trim(buf);
    if (strcmp(buf, "left")   == 0 || strcmp(buf, "l") == 0) return EDGE_LEFT;
    if (strcmp(buf, "right")  == 0 || strcmp(buf, "r") == 0) return EDGE_RIGHT;
    if (strcmp(buf, "top")    == 0 || strcmp(buf, "t") == 0) return EDGE_TOP;
    if (strcmp(buf, "bottom") == 0 || strcmp(buf, "b") == 0) return EDGE_BOTTOM;
    return EDGE_NONE;
}

static const char *edge_name(Edge e) {
    switch (e) {
    case EDGE_LEFT:   return "left";
    case EDGE_RIGHT:  return "right";
    case EDGE_TOP:    return "top";
    case EDGE_BOTTOM: return "bottom";
    default:          return "?";
    }
}

static const char *orientation_short(int o) {
    switch (o) {
    case DMDO_DEFAULT: return "Landscape";
    case DMDO_90:      return "Portrait (90)";
    case DMDO_180:     return "Landscape (180)";
    case DMDO_270:     return "Portrait (270)";
    default:           return "Unknown";
    }
}

static BOOL is_portrait(int orientation) {
    return orientation == DMDO_90 || orientation == DMDO_270;
}

/* ================================================================== */
/*  Orientation-aware edge mapping                                     */
/* ================================================================== */

static Edge physical_to_sw_edge(Edge physical, int orientation) {
    if (!is_portrait(orientation))
        return physical;
    if (orientation == DMDO_90) {
        switch (physical) {
        case EDGE_LEFT:   return EDGE_TOP;
        case EDGE_RIGHT:  return EDGE_BOTTOM;
        case EDGE_TOP:    return EDGE_RIGHT;
        case EDGE_BOTTOM: return EDGE_LEFT;
        default: return physical;
        }
    }
    switch (physical) {
    case EDGE_LEFT:   return EDGE_BOTTOM;
    case EDGE_RIGHT:  return EDGE_TOP;
    case EDGE_TOP:    return EDGE_LEFT;
    case EDGE_BOTTOM: return EDGE_RIGHT;
    default: return physical;
    }
}

static BOOL is_vertical_edge(Edge e) {
    return e == EDGE_LEFT || e == EDGE_RIGHT;
}

static long edge_length(RECT *r, Edge e) {
    if (is_vertical_edge(e))
        return r->bottom - r->top;
    return r->right - r->left;
}

/* ================================================================== */
/*  Monitor enumeration                                                */
/* ================================================================== */

static BOOL CALLBACK monitor_enum_proc(HMONITOR hMon, HDC hdc,
                                        LPRECT rect, LPARAM lp)
{
    (void)hdc; (void)lp;
    if (g_monitor_count < MAX_MONITORS) {
        MonitorInfo *m = &g_monitors[g_monitor_count];
        memset(m, 0, sizeof(*m));
        m->hmon = hMon;
        m->rect = *rect;
        g_monitor_count++;
    }
    return TRUE;
}

static int cmp_monitor(const void *a, const void *b) {
    const MonitorInfo *ma = (const MonitorInfo *)a;
    const MonitorInfo *mb = (const MonitorInfo *)b;
    if (ma->rect.left != mb->rect.left)
        return (int)(ma->rect.left - mb->rect.left);
    return (int)(ma->rect.top - mb->rect.top);
}

static void enumerate_monitors(void) {
    g_monitor_count = 0;
    EnumDisplayMonitors(NULL, NULL, monitor_enum_proc, 0);
    qsort(g_monitors, g_monitor_count, sizeof(MonitorInfo), cmp_monitor);

    for (int i = 0; i < g_monitor_count; i++) {
        g_monitors[i].id = i + 1;

        MONITORINFOEXA mi;
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoA(g_monitors[i].hmon, (MONITORINFO *)&mi)) {
            strncpy(g_monitors[i].device, mi.szDevice,
                    sizeof(g_monitors[i].device) - 1);
            g_monitors[i].primary =
                (mi.dwFlags & MONITORINFOF_PRIMARY) ? TRUE : FALSE;
        }

        DISPLAY_DEVICEA dd;
        dd.cb = sizeof(dd);
        for (int a = 0; EnumDisplayDevicesA(NULL, a, &dd, 0); a++) {
            if (strcmp(dd.DeviceName, g_monitors[i].device) == 0) {
                strncpy(g_monitors[i].adapter, dd.DeviceString,
                        sizeof(g_monitors[i].adapter) - 1);
                DISPLAY_DEVICEA mon;
                mon.cb = sizeof(mon);
                if (EnumDisplayDevicesA(dd.DeviceName, 0, &mon, 0))
                    strncpy(g_monitors[i].name, mon.DeviceString,
                            sizeof(g_monitors[i].name) - 1);
                break;
            }
            dd.cb = sizeof(dd);
        }

        if (g_monitors[i].name[0] == '\0')
            strncpy(g_monitors[i].name, g_monitors[i].device,
                    sizeof(g_monitors[i].name) - 1);

        DEVMODEA dm;
        memset(&dm, 0, sizeof(dm));
        dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsA(g_monitors[i].device,
                                 ENUM_CURRENT_SETTINGS, &dm)) {
            g_monitors[i].width       = dm.dmPelsWidth;
            g_monitors[i].height      = dm.dmPelsHeight;
            g_monitors[i].refresh     = dm.dmDisplayFrequency;
            g_monitors[i].orientation = dm.dmDisplayOrientation;
        }
    }
}

/* ================================================================== */
/*  Display: monitors table                                            */
/* ================================================================== */

static void print_hr(int cols[], int n) {
    printf("  +");
    for (int c = 0; c < n; c++) {
        for (int j = 0; j < cols[c] + 2; j++) putchar('-');
        putchar('+');
    }
    putchar('\n');
}

static void show_monitors(void) {
    if (g_monitor_count == 0) {
        printf("  No monitors detected.\n");
        return;
    }

    int c[] = {3, 4, 10, 14, 11};
    for (int i = 0; i < g_monitor_count; i++) {
        int nl = (int)strlen(g_monitors[i].name);
        if (nl > c[1]) c[1] = nl;
    }
    if (c[1] > 36) c[1] = 36;

    printf("\n");
    print_hr(c, 5);
    printf("  | %-*s | %-*s | %-*s | %-*s | %-*s |\n",
           c[0], " # ", c[1], "Name", c[2], "Resolution",
           c[3], "Position", c[4], "Orientation");
    print_hr(c, 5);

    for (int i = 0; i < g_monitor_count; i++) {
        MonitorInfo *m = &g_monitors[i];
        char id_s[8];   sprintf(id_s, "%d%s", m->id, m->primary ? "*" : " ");
        char res_s[32]; sprintf(res_s, "%dx%d@%dHz", m->width, m->height, m->refresh);
        char pos_s[40]; sprintf(pos_s, "(%ld,%ld)-(%ld,%ld)",
                                m->rect.left, m->rect.top,
                                m->rect.right, m->rect.bottom);

        printf("  | %-*s | %-*.*s | %-*s | %-*s | %-*s |\n",
               c[0], id_s, c[1], c[1], m->name,
               c[2], res_s, c[3], pos_s,
               c[4], orientation_short(m->orientation));
    }
    print_hr(c, 5);
    printf("  (* = primary monitor)\n\n");
}

/* ================================================================== */
/*  Display: ASCII layout                                              */
/* ================================================================== */

static void show_layout(void) {
    if (g_monitor_count == 0) return;

    long min_x = LONG_MAX, max_x = LONG_MIN;
    long min_y = LONG_MAX, max_y = LONG_MIN;
    for (int i = 0; i < g_monitor_count; i++) {
        RECT *r = &g_monitors[i].rect;
        if (r->left   < min_x) min_x = r->left;
        if (r->right  > max_x) max_x = r->right;
        if (r->top    < min_y) min_y = r->top;
        if (r->bottom > max_y) max_y = r->bottom;
    }
    long total_w = max_x - min_x;
    long total_h = max_y - min_y;
    if (total_w <= 0 || total_h <= 0) return;

    int art_w = 60;
    double scale = (double)art_w / total_w;
    int art_h = (int)(total_h * scale * 0.45);
    if (art_h < 4)  art_h = 4;
    if (art_h > 20) art_h = 20;

    char *grid = (char *)calloc((art_w + 1) * (art_h + 1), 1);
    if (!grid) return;
    for (int y = 0; y < art_h; y++)
        for (int x = 0; x < art_w; x++)
            grid[y * art_w + x] = ' ';

    for (int i = 0; i < g_monitor_count; i++) {
        RECT *r = &g_monitors[i].rect;
        int x1 = (int)((r->left   - min_x) * scale);
        int x2 = (int)((r->right  - min_x) * scale) - 1;
        int y1 = (int)((r->top    - min_y) * scale * 0.45);
        int y2 = (int)((r->bottom - min_y) * scale * 0.45) - 1;
        if (x1 < 0) x1 = 0; if (x2 >= art_w) x2 = art_w - 1;
        if (y1 < 0) y1 = 0; if (y2 >= art_h) y2 = art_h - 1;

        for (int x = x1; x <= x2; x++) {
            grid[y1 * art_w + x] = '-';
            grid[y2 * art_w + x] = '-';
        }
        for (int y = y1; y <= y2; y++) {
            grid[y * art_w + x1] = '|';
            grid[y * art_w + x2] = '|';
        }
        grid[y1*art_w+x1] = '+'; grid[y1*art_w+x2] = '+';
        grid[y2*art_w+x1] = '+'; grid[y2*art_w+x2] = '+';

        int cy = (y1 + y2) / 2, cx = (x1 + x2) / 2;
        int box_w = x2 - x1 - 1;

        char label[16];
        sprintf(label, "[%d]", g_monitors[i].id);
        int ll = (int)strlen(label);
        int lx = cx - ll / 2;
        if (lx < x1 + 1) lx = x1 + 1;
        if (cy - 1 > y1 && cy - 1 < y2)
            for (int j = 0; j < ll && lx + j < x2; j++)
                grid[(cy - 1) * art_w + lx + j] = label[j];

        if (box_w > 3 && cy > y1 && cy < y2) {
            char sname[40];
            strncpy(sname, g_monitors[i].name, sizeof(sname) - 1);
            sname[sizeof(sname) - 1] = '\0';
            if ((int)strlen(sname) > box_w - 1) sname[box_w - 1] = '\0';
            int snl = (int)strlen(sname);
            int sx = cx - snl / 2;
            if (sx < x1 + 1) sx = x1 + 1;
            for (int j = 0; j < snl && sx + j < x2; j++)
                grid[cy * art_w + sx + j] = sname[j];
        }

        if (is_portrait(g_monitors[i].orientation) && cy+1 > y1 && cy+1 < y2) {
            const char *tag = "(Portrait)";
            int tl = (int)strlen(tag), tx = cx - tl / 2;
            if (tx < x1 + 1) tx = x1 + 1;
            for (int j = 0; j < tl && tx + j < x2; j++)
                grid[(cy + 1) * art_w + tx + j] = tag[j];
        }
    }

    printf("  Monitor Layout:\n\n");
    for (int y = 0; y < art_h; y++) {
        printf("    ");
        for (int x = 0; x < art_w; x++) putchar(grid[y * art_w + x]);
        putchar('\n');
    }
    printf("\n");
    free(grid);
}

/* ================================================================== */
/*  Rules display                                                      */
/* ================================================================== */

static void show_rules(void) {
    EnterCriticalSection(&g_rule_lock);
    if (g_rule_count == 0) {
        printf("  No rules defined.\n\n");
        LeaveCriticalSection(&g_rule_lock);
        return;
    }
    printf("\n");
    for (int i = 0; i < g_rule_count; i++) {
        Rule *r = &g_rules[i];
        const char *fn = (r->from_monitor >= 1 && r->from_monitor <= g_monitor_count)
                         ? g_monitors[r->from_monitor - 1].name : "?";
        const char *tn = (r->to_monitor >= 1 && r->to_monitor <= g_monitor_count)
                         ? g_monitors[r->to_monitor - 1].name : "?";
        printf("  %d. Monitor %d [%s] --> Monitor %d [%s]\n",
               i + 1, r->from_monitor, edge_name(r->from_edge),
               r->to_monitor, edge_name(r->to_edge));
        printf("     %s  -->  %s\n", fn, tn);
    }
    printf("\n");
    LeaveCriticalSection(&g_rule_lock);
}

/* ================================================================== */
/*  Config file I/O                                                    */
/* ================================================================== */

static void get_config_path(const char *arg) {
    if (arg) { strncpy(g_config_path, arg, sizeof(g_config_path) - 1); return; }
    GetModuleFileNameA(NULL, g_config_path, sizeof(g_config_path));
    char *slash = strrchr(g_config_path, '\\');
    if (!slash) slash = strrchr(g_config_path, '/');
    if (slash) *(slash + 1) = '\0'; else g_config_path[0] = '\0';
    strncat(g_config_path, "config.ini",
            sizeof(g_config_path) - strlen(g_config_path) - 1);
}

static void create_default_config(void) {
    FILE *f = fopen(g_config_path, "w");
    if (!f) return;
    fprintf(f,
        "# Move Cursor - Configuration\n"
        "# Use 'wrap' command in console to auto-generate rules.\n"
        "#\n"
        "# rule = from_monitor, from_edge, to_monitor, to_edge\n"
        "# Edges: left, right, top, bottom\n\n"
    );
    fclose(f);
}

static void load_rules_from_file(void) {
    FILE *f = fopen(g_config_path, "r");
    if (!f) { create_default_config(); f = fopen(g_config_path, "r"); if (!f) return; }

    EnterCriticalSection(&g_rule_lock);
    g_rule_count = 0;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        str_trim(line);
        if (line[0] == '#' || line[0] == ';' || line[0] == '\0') continue;
        if (strncmp(line, "rule", 4) == 0) {
            char *eq = strchr(line, '=');
            if (!eq) continue;
            int fm, tm; char fe[32], te[32];
            if (sscanf(eq+1, " %d , %31[^,] , %d , %31[^\n]", &fm, fe, &tm, te) == 4) {
                Edge ef = parse_edge(fe), et = parse_edge(te);
                if (ef != EDGE_NONE && et != EDGE_NONE && g_rule_count < MAX_RULES) {
                    g_rules[g_rule_count].from_monitor = fm;
                    g_rules[g_rule_count].from_edge    = ef;
                    g_rules[g_rule_count].to_monitor   = tm;
                    g_rules[g_rule_count].to_edge      = et;
                    g_rule_count++;
                }
            }
        }
    }
    LeaveCriticalSection(&g_rule_lock);
    fclose(f);
}

static void save_rules_to_file(void) {
    FILE *f = fopen(g_config_path, "w");
    if (!f) { printf("  ERROR: cannot write to %s\n", g_config_path); return; }
    fprintf(f, "# Move Cursor - Configuration (auto-saved)\n#\n"
               "# rule = from_monitor, from_edge, to_monitor, to_edge\n\n");
    EnterCriticalSection(&g_rule_lock);
    for (int i = 0; i < g_rule_count; i++)
        fprintf(f, "rule = %d, %s, %d, %s\n",
                g_rules[i].from_monitor, edge_name(g_rules[i].from_edge),
                g_rules[i].to_monitor,   edge_name(g_rules[i].to_edge));
    LeaveCriticalSection(&g_rule_lock);
    fclose(f);
    printf("  Saved %d rule(s) to %s\n", g_rule_count, g_config_path);
}

/* ================================================================== */
/*  Edge detection & teleport                                          */
/* ================================================================== */

static int find_monitor(POINT pt) {
    for (int i = 0; i < g_monitor_count; i++) {
        RECT *r = &g_monitors[i].rect;
        if (pt.x >= r->left && pt.x < r->right &&
            pt.y >= r->top  && pt.y < r->bottom)
            return i + 1;
    }
    int best = 0; long best_d = LONG_MAX;
    for (int i = 0; i < g_monitor_count; i++) {
        RECT *r = &g_monitors[i].rect;
        long dx = 0, dy = 0;
        if (pt.x < r->left) dx = r->left - pt.x;
        else if (pt.x >= r->right) dx = pt.x - r->right + 1;
        if (pt.y < r->top) dy = r->top - pt.y;
        else if (pt.y >= r->bottom) dy = pt.y - r->bottom + 1;
        long d = dx + dy;
        if (d < best_d) { best_d = d; best = i + 1; }
    }
    return best;
}

static Edge detect_edge(POINT pt, int mon) {
    if (mon < 1 || mon > g_monitor_count) return EDGE_NONE;
    RECT *r = &g_monitors[mon - 1].rect;
    if (pt.x <= r->left)       return EDGE_LEFT;
    if (pt.x >= r->right - 1)  return EDGE_RIGHT;
    if (pt.y <= r->top)        return EDGE_TOP;
    if (pt.y >= r->bottom - 1) return EDGE_BOTTOM;
    return EDGE_NONE;
}

static POINT calc_target(POINT pt, int fm, Edge fe, int tm, Edge te) {
    RECT *src = &g_monitors[fm - 1].rect;
    RECT *dst = &g_monitors[tm - 1].rect;
    long src_len = edge_length(src, fe);
    double rel = 0.5;
    if (src_len > 1) {
        if (is_vertical_edge(fe))
            rel = (double)(pt.y - src->top)  / (src_len - 1);
        else
            rel = (double)(pt.x - src->left) / (src_len - 1);
    }
    long dst_len = edge_length(dst, te);
    POINT t;
    switch (te) {
    case EDGE_LEFT:   t.x = dst->left + 2;   t.y = dst->top + (long)(rel*(dst_len-1)); break;
    case EDGE_RIGHT:  t.x = dst->right - 3;  t.y = dst->top + (long)(rel*(dst_len-1)); break;
    case EDGE_TOP:    t.x = dst->left + (long)(rel*(dst_len-1)); t.y = dst->top + 2;    break;
    case EDGE_BOTTOM: t.x = dst->left + (long)(rel*(dst_len-1)); t.y = dst->bottom - 3; break;
    default:          t.x = dst->left + (dst->right-dst->left)/2;
                      t.y = dst->top + (dst->bottom-dst->top)/2; break;
    }
    return t;
}

/* ================================================================== */
/*  Mouse hook                                                         */
/* ================================================================== */

static LRESULT CALLBACK mouse_hook_proc(int nCode, WPARAM wParam, LPARAM lParam)
{
    if (nCode >= 0 && g_hook_enabled && wParam == WM_MOUSEMOVE) {
        MSLLHOOKSTRUCT *ms = (MSLLHOOKSTRUCT *)lParam;
        POINT pt = ms->pt;

        if (g_cooldown) {
            long dx = pt.x - g_last_tp.x, dy = pt.y - g_last_tp.y;
            if (dx*dx + dy*dy > COOLDOWN_DIST_SQ) g_cooldown = FALSE;
            else return CallNextHookEx(g_hook, nCode, wParam, lParam);
        }

        int mon = find_monitor(pt);
        if (mon > 0) {
            Edge edge = detect_edge(pt, mon);
            if (edge != EDGE_NONE) {
                EnterCriticalSection(&g_rule_lock);
                for (int i = 0; i < g_rule_count; i++) {
                    Rule *r = &g_rules[i];
                    if (r->from_monitor == mon && r->from_edge == edge &&
                        r->to_monitor >= 1 && r->to_monitor <= g_monitor_count) {
                        POINT target = calc_target(pt, mon, edge,
                                                   r->to_monitor, r->to_edge);
                        LeaveCriticalSection(&g_rule_lock);
                        SetCursorPos(target.x, target.y);
                        g_cooldown = TRUE;
                        g_last_tp  = target;
                        return 1;
                    }
                }
                LeaveCriticalSection(&g_rule_lock);
            }
        }
    }
    return CallNextHookEx(g_hook, nCode, wParam, lParam);
}

/* ================================================================== */
/*  wrap / wrapv commands                                              */
/* ================================================================== */

static void add_rule_internal(int fm, Edge fe, int tm, Edge te) {
    if (g_rule_count >= MAX_RULES) return;
    g_rules[g_rule_count].from_monitor = fm;
    g_rules[g_rule_count].from_edge    = fe;
    g_rules[g_rule_count].to_monitor   = tm;
    g_rules[g_rule_count].to_edge      = te;
    g_rule_count++;
}

static void cmd_wrap(const char *args) {
    int left_id = 0, right_id = 0;
    if (sscanf(args, " %d %d", &left_id, &right_id) != 2) {
        printf("\n  Usage: wrap <left_monitor> <right_monitor>\n");
        printf("  Example: wrap 1 3\n\n");
        return;
    }
    if (left_id < 1 || left_id > g_monitor_count ||
        right_id < 1 || right_id > g_monitor_count) {
        printf("  Invalid monitor number (you have %d).\n", g_monitor_count);
        return;
    }
    if (left_id == right_id) { printf("  Must be different monitors.\n"); return; }

    MonitorInfo *lm = &g_monitors[left_id - 1];
    MonitorInfo *rm = &g_monitors[right_id - 1];
    Edge lm_left  = physical_to_sw_edge(EDGE_LEFT,  lm->orientation);
    Edge rm_right = physical_to_sw_edge(EDGE_RIGHT, rm->orientation);

    EnterCriticalSection(&g_rule_lock);
    int nc = 0;
    for (int i = 0; i < g_rule_count; i++) {
        Rule *r = &g_rules[i];
        if (r->from_monitor == left_id  && r->from_edge == lm_left)  continue;
        if (r->from_monitor == right_id && r->from_edge == rm_right) continue;
        g_rules[nc++] = g_rules[i];
    }
    g_rule_count = nc;
    add_rule_internal(left_id,  lm_left,  right_id, rm_right);
    add_rule_internal(right_id, rm_right, left_id,  lm_left);
    LeaveCriticalSection(&g_rule_lock);

    printf("\n  Wrap rules created:\n");
    printf("  1. Mon %d [%s] --> Mon %d [%s]  (%s -> %s)\n",
           left_id, edge_name(lm_left), right_id, edge_name(rm_right),
           lm->name, rm->name);
    printf("  2. Mon %d [%s] --> Mon %d [%s]  (%s -> %s)\n",
           right_id, edge_name(rm_right), left_id, edge_name(lm_left),
           rm->name, lm->name);
    if (is_portrait(lm->orientation))
        printf("  (Mon %d portrait: phys left = sw %s)\n", left_id, edge_name(lm_left));
    if (is_portrait(rm->orientation))
        printf("  (Mon %d portrait: phys right = sw %s)\n", right_id, edge_name(rm_right));
    printf("  Type 'save' to persist.\n\n");
}

static void cmd_wrapv(const char *args) {
    int top_id = 0, bot_id = 0;
    if (sscanf(args, " %d %d", &top_id, &bot_id) != 2) {
        printf("\n  Usage: wrapv <top_monitor> <bottom_monitor>\n\n");
        return;
    }
    if (top_id < 1 || top_id > g_monitor_count ||
        bot_id < 1 || bot_id > g_monitor_count) {
        printf("  Invalid monitor number.\n"); return;
    }
    if (top_id == bot_id) { printf("  Must be different monitors.\n"); return; }

    MonitorInfo *tm = &g_monitors[top_id - 1];
    MonitorInfo *bm = &g_monitors[bot_id - 1];
    Edge t_top = physical_to_sw_edge(EDGE_TOP,    tm->orientation);
    Edge b_bot = physical_to_sw_edge(EDGE_BOTTOM, bm->orientation);

    EnterCriticalSection(&g_rule_lock);
    int nc = 0;
    for (int i = 0; i < g_rule_count; i++) {
        Rule *r = &g_rules[i];
        if (r->from_monitor == top_id && r->from_edge == t_top) continue;
        if (r->from_monitor == bot_id && r->from_edge == b_bot) continue;
        g_rules[nc++] = g_rules[i];
    }
    g_rule_count = nc;
    add_rule_internal(top_id, t_top, bot_id, b_bot);
    add_rule_internal(bot_id, b_bot, top_id, t_top);
    LeaveCriticalSection(&g_rule_lock);

    printf("\n  Vertical wrap rules created:\n");
    printf("  1. Mon %d [%s] --> Mon %d [%s]\n", top_id, edge_name(t_top), bot_id, edge_name(b_bot));
    printf("  2. Mon %d [%s] --> Mon %d [%s]\n", bot_id, edge_name(b_bot), top_id, edge_name(t_top));
    printf("  Type 'save' to persist.\n\n");
}

/* ================================================================== */
/*  Console management (AllocConsole / FreeConsole)                    */
/* ================================================================== */

static void console_open(void);  /* forward decl */

static BOOL WINAPI console_ctrl_handler(DWORD type) {
    if (type == CTRL_CLOSE_EVENT) {
        /*
         * GUI subsystem app: FreeConsole prevents process termination.
         * The console window is destroyed, but our process lives on
         * with the tray icon.
         */
        g_console_visible = FALSE;
        g_console_hwnd = NULL;
        FreeConsole();
        return TRUE;
    }
    if (type == CTRL_C_EVENT) {
        return TRUE;  /* ignore Ctrl+C in console */
    }
    return FALSE;
}

static void console_print_banner(void) {
    printf("\n");
    printf("  Move Cursor - Edge Teleporter\n");
    printf("  ==============================\n");
    printf("  Type 'help' for commands. Close window to minimize to tray.\n");
}

static unsigned __stdcall input_thread_func(void *arg);

static void console_open(void) {
    if (g_console_visible) {
        /* Already open - just bring to front */
        if (g_console_hwnd) {
            ShowWindow(g_console_hwnd, SW_SHOW);
            SetForegroundWindow(g_console_hwnd);
        }
        return;
    }

    if (!AllocConsole()) return;

    /* Redirect C stdio to the new console */
    freopen("CONIN$",  "r", stdin);
    freopen("CONOUT$", "w", stdout);
    freopen("CONOUT$", "w", stderr);

    /* Nicer console title */
    SetConsoleTitleW(L"Move Cursor");

    g_console_hwnd = GetConsoleWindow();
    g_console_visible = TRUE;

    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    console_print_banner();
    show_monitors();
    show_layout();

    if (g_rule_count > 0) {
        printf("  %d rule(s) active.\n\n", g_rule_count);
    } else {
        printf("  No rules. Use 'wrap <left> <right>' to set up.\n\n");
    }

    /* Start a fresh input thread */
    _beginthreadex(NULL, 0, input_thread_func, NULL, 0, NULL);
}

/* ================================================================== */
/*  Tray icon                                                          */
/* ================================================================== */

static void tray_add(void) {
    memset(&g_nid, 0, sizeof(g_nid));
    g_nid.cbSize = sizeof(g_nid);
    g_nid.hWnd   = g_tray_hwnd;
    g_nid.uID    = 1;
    g_nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE;
    g_nid.uCallbackMessage = WM_TRAYICON;
    g_nid.hIcon  = LoadIconW(NULL, IDI_APPLICATION);
    wcscpy(g_nid.szTip, L"Move Cursor - Edge Teleporter");
    Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void tray_remove(void) {
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
}

static void tray_update_tooltip(void) {
    _snwprintf(g_nid.szTip, 127,
               L"Move Cursor [%hs] - %d rule(s)",
               g_hook_enabled ? "ON" : "OFF", g_rule_count);
    g_nid.uFlags = NIF_TIP;
    Shell_NotifyIconW(NIM_MODIFY, &g_nid);
}

static void tray_show_menu(void) {
    POINT pt;
    GetCursorPos(&pt);

    HMENU menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, IDM_SHOWCONSOLE,
                g_console_visible ? L"Hide Console" : L"Show Console");
    AppendMenuW(menu, MF_STRING | (g_hook_enabled ? MF_CHECKED : 0),
                IDM_TOGGLE_HOOK, L"Teleport Enabled");
    AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
    AppendMenuW(menu, MF_STRING, IDM_QUIT, L"Quit");

    /* Required for menu to dismiss properly */
    SetForegroundWindow(g_tray_hwnd);
    TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, g_tray_hwnd, NULL);
    PostMessage(g_tray_hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
}

/* ================================================================== */
/*  Hidden window for tray messages                                    */
/* ================================================================== */

static LRESULT CALLBACK tray_wnd_proc(HWND hwnd, UINT msg,
                                       WPARAM wParam, LPARAM lParam)
{
    switch (msg) {
    case WM_TRAYICON:
        switch (LOWORD(lParam)) {
        case WM_LBUTTONDBLCLK:
            console_open();
            break;
        case WM_RBUTTONUP:
            tray_show_menu();
            break;
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDM_SHOWCONSOLE:
            if (g_console_visible) {
                /* Hide console */
                g_console_visible = FALSE;
                g_console_hwnd = NULL;
                FreeConsole();
            } else {
                console_open();
            }
            break;
        case IDM_TOGGLE_HOOK:
            g_hook_enabled = !g_hook_enabled;
            tray_update_tooltip();
            break;
        case IDM_QUIT:
            tray_remove();
            PostQuitMessage(0);
            break;
        }
        return 0;

    case WM_DESTROY:
        tray_remove();
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

static void create_tray_window(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc   = tray_wnd_proc;
    wc.hInstance      = GetModuleHandleW(NULL);
    wc.lpszClassName  = L"MoveCursorTray";
    RegisterClassW(&wc);

    g_tray_hwnd = CreateWindowExW(
        0, L"MoveCursorTray", L"MoveCursorTray",
        0, 0, 0, 0, 0,
        HWND_MESSAGE, NULL, wc.hInstance, NULL);
}

/* ================================================================== */
/*  Interactive shell commands                                         */
/* ================================================================== */

static void cmd_help(void) {
    printf("\n");
    printf("  -- Info --\n");
    printf("    monitors                     Monitor list\n");
    printf("    layout                       ASCII art layout\n");
    printf("    rules                        Current rules\n");
    printf("    status                       Status\n");
    printf("\n");
    printf("  -- Smart Rules --\n");
    printf("    wrap  <left> <right>         Horizontal wrap (auto orient)\n");
    printf("    wrapv <top>  <bottom>        Vertical wrap (auto orient)\n");
    printf("\n");
    printf("  -- Manual Rules --\n");
    printf("    add <M1>,<E1>,<M2>,<E2>      Add rule\n");
    printf("    del <N>                      Delete rule #N\n");
    printf("    clear                        Delete all rules\n");
    printf("\n");
    printf("  -- Control --\n");
    printf("    on / off                     Toggle teleportation\n");
    printf("    save                         Save rules to config\n");
    printf("    reload                       Reload from config\n");
    printf("    hide                         Minimize to tray\n");
    printf("    quit                         Exit program\n");
    printf("\n");
    printf("  Edge shortcuts: l=left  r=right  t=top  b=bottom\n\n");
}

static void cmd_add(const char *args) {
    int fm, tm; char fe[32], te[32];
    if (sscanf(args, " %d , %31[^,] , %d , %31s", &fm, fe, &tm, te) != 4) {
        printf("  Usage: add <from_mon>,<from_edge>,<to_mon>,<to_edge>\n"); return;
    }
    Edge ef = parse_edge(fe), et = parse_edge(te);
    if (ef == EDGE_NONE || et == EDGE_NONE) {
        printf("  Invalid edge.\n"); return;
    }
    if (fm < 1 || fm > g_monitor_count || tm < 1 || tm > g_monitor_count) {
        printf("  Invalid monitor number.\n"); return;
    }
    EnterCriticalSection(&g_rule_lock);
    if (g_rule_count >= MAX_RULES) { printf("  Max rules.\n"); LeaveCriticalSection(&g_rule_lock); return; }
    add_rule_internal(fm, ef, tm, et);
    printf("  Rule %d: Mon %d [%s] --> Mon %d [%s]\n",
           g_rule_count, fm, edge_name(ef), tm, edge_name(et));
    LeaveCriticalSection(&g_rule_lock);
    tray_update_tooltip();
}

static void cmd_del(const char *args) {
    int n = 0;
    if (sscanf(args, " %d", &n) != 1 || n < 1) { printf("  Usage: del <N>\n"); return; }
    EnterCriticalSection(&g_rule_lock);
    if (n > g_rule_count) {
        printf("  No such rule.\n"); LeaveCriticalSection(&g_rule_lock); return;
    }
    Rule d = g_rules[n-1];
    for (int i = n-1; i < g_rule_count-1; i++) g_rules[i] = g_rules[i+1];
    g_rule_count--;
    printf("  Deleted: Mon %d [%s] --> Mon %d [%s]\n",
           d.from_monitor, edge_name(d.from_edge), d.to_monitor, edge_name(d.to_edge));
    LeaveCriticalSection(&g_rule_lock);
    tray_update_tooltip();
}

static void cmd_clear(void) {
    EnterCriticalSection(&g_rule_lock);
    int old = g_rule_count; g_rule_count = 0;
    LeaveCriticalSection(&g_rule_lock);
    printf("  Cleared %d rule(s).\n", old);
    tray_update_tooltip();
}

static void cmd_status(void) {
    printf("\n  Hook:      %s\n", g_hook_enabled ? "ON" : "OFF");
    printf("  Rules:     %d\n", g_rule_count);
    printf("  Monitors:  %d\n", g_monitor_count);
    printf("  Config:    %s\n\n", g_config_path);
}

/* ================================================================== */
/*  Input thread                                                       */
/* ================================================================== */

static unsigned __stdcall input_thread_func(void *arg) {
    (void)arg;
    char line[256];

    while (g_console_visible) {
        printf("> ");
        fflush(stdout);

        if (!fgets(line, sizeof(line), stdin)) break;
        if (!g_console_visible) break;

        str_trim(line);
        if (line[0] == '\0') continue;

        char cmd[64] = {0}, rest[256] = {0};
        sscanf(line, "%63s %255[^\n]", cmd, rest);
        str_lower(cmd);

        if (strcmp(cmd, "help") == 0 || strcmp(cmd, "?") == 0)
            cmd_help();
        else if (strcmp(cmd, "monitors") == 0 || strcmp(cmd, "mon") == 0) {
            enumerate_monitors(); show_monitors();
        }
        else if (strcmp(cmd, "layout") == 0 || strcmp(cmd, "map") == 0)
            show_layout();
        else if (strcmp(cmd, "rules") == 0)
            show_rules();
        else if (strcmp(cmd, "wrap") == 0)
            cmd_wrap(rest);
        else if (strcmp(cmd, "wrapv") == 0)
            cmd_wrapv(rest);
        else if (strcmp(cmd, "add") == 0)
            cmd_add(rest);
        else if (strcmp(cmd, "del") == 0 || strcmp(cmd, "rm") == 0)
            cmd_del(rest);
        else if (strcmp(cmd, "clear") == 0)
            cmd_clear();
        else if (strcmp(cmd, "save") == 0)
            save_rules_to_file();
        else if (strcmp(cmd, "reload") == 0) {
            load_rules_from_file();
            printf("  Reloaded %d rule(s).\n", g_rule_count);
            tray_update_tooltip();
        }
        else if (strcmp(cmd, "on") == 0 || strcmp(cmd, "enable") == 0) {
            g_hook_enabled = TRUE;
            printf("  Teleportation ON.\n");
            tray_update_tooltip();
        }
        else if (strcmp(cmd, "off") == 0 || strcmp(cmd, "disable") == 0) {
            g_hook_enabled = FALSE;
            printf("  Teleportation OFF.\n");
            tray_update_tooltip();
        }
        else if (strcmp(cmd, "status") == 0)
            cmd_status();
        else if (strcmp(cmd, "hide") == 0) {
            printf("  Minimizing to tray...\n");
            Sleep(200);
            g_console_visible = FALSE;
            g_console_hwnd = NULL;
            FreeConsole();
            break;
        }
        else if (strcmp(cmd, "quit") == 0 || strcmp(cmd, "exit") == 0 ||
                 strcmp(cmd, "q") == 0) {
            tray_remove();
            PostThreadMessage(g_main_thread_id, WM_QUIT, 0, 0);
            break;
        }
        else
            printf("  Unknown: '%s'. Type 'help'.\n", cmd);
    }
    return 0;
}

/* ================================================================== */
/*  DPI awareness                                                      */
/* ================================================================== */

static void enable_dpi_awareness(void) {
    typedef BOOL    (WINAPI *fn_SetDpiCtx)(HANDLE);
    typedef HRESULT (WINAPI *fn_SetDpiAware)(int);

    HMODULE u32 = GetModuleHandleW(L"user32.dll");
    if (u32) {
        fn_SetDpiCtx p = (fn_SetDpiCtx)GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (p && p((HANDLE)(intptr_t)-4)) return;
    }
    HMODULE shcore = LoadLibraryW(L"shcore.dll");
    if (shcore) {
        fn_SetDpiAware p = (fn_SetDpiAware)GetProcAddress(shcore, "SetProcessDpiAwareness");
        if (p) { p(2); return; }
    }
    SetProcessDPIAware();
}

/* ================================================================== */
/*  Main                                                               */
/* ================================================================== */

int main(int argc, char *argv[]) {
    enable_dpi_awareness();
    InitializeCriticalSection(&g_rule_lock);
    g_main_thread_id = GetCurrentThreadId();

    /* Detach from parent console (we're a GUI app, will AllocConsole ourselves) */
    FreeConsole();

    /* Monitors */
    enumerate_monitors();
    if (g_monitor_count == 0) {
        MessageBoxW(NULL, L"No monitors detected.", L"Move Cursor", MB_ICONERROR);
        return 1;
    }

    /* Config */
    get_config_path(argc > 1 ? argv[1] : NULL);
    load_rules_from_file();

    /* Hidden window + tray icon */
    create_tray_window();
    tray_add();
    tray_update_tooltip();

    /* Mouse hook */
    g_hook = SetWindowsHookExW(WH_MOUSE_LL, mouse_hook_proc,
                                GetModuleHandle(NULL), 0);
    if (!g_hook) {
        MessageBoxW(NULL, L"Failed to install mouse hook.", L"Move Cursor", MB_ICONERROR);
        tray_remove();
        return 1;
    }

    /* Open console on first launch */
    console_open();

    /* Message pump (handles mouse hook + tray messages) */
    MSG msg;
    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    if (g_hook) UnhookWindowsHookEx(g_hook);
    if (g_console_visible) FreeConsole();
    tray_remove();
    DeleteCriticalSection(&g_rule_lock);
    return 0;
}
