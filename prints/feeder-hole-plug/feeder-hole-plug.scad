// Plug for the 75 gal cover: closes the opening where the MA-Feeder sat
// (feeder removed 2026-11-28; a nerite got out through it while we were away).
// Opening measured by the user 2026-12-12: 57 x 58 mm through a 7.5 mm cover.
//
// Press fit: the body is a hair under the hole size and each side carries
// crush ribs that stand proud of the hole by `interference`. The ribs shave or
// flex as it goes in, so the fit stays tight even if the print is a little off.
// A lip on top stops it from dropping through and covers any gap at the edge.
//
// Print in PETG LIP-DOWN (flat top on the bed), no supports, 0.2 mm layers,
// 3+ walls, 20% infill. Print part = "test" first: a 3 mm tall slice that
// checks the fit in a few minutes before the full plug.
//
// Too loose -> raise interference by 0.1. Won't go in -> lower it by 0.1.
// The hole's corners: if they are rounded more than corner_r, raise corner_r.

part         = "plug";  // "plug" or "test"

hole_x       = 57.0;    // opening, short side (mm)
hole_y       = 58.0;    // opening, long side (mm)
cover_t      = 7.5;     // cover thickness = plug depth, sits flush underneath

body_gap     = 0.15;    // body is this much under the hole on each side
interference = 0.30;    // ribs stand this far past the hole edge on each side
rib_w        = 2.0;     // rib width along the wall
ribs_per_side = 3;
corner_r     = 1.5;     // body corner radius (clears a sharp or slightly rounded hole corner)
lead_in      = 1.0;     // chamfer at the bottom of body and ribs so it starts easily

wall         = 2.4;     // body is a hollow shell: a little give helps the press fit
lip_over     = 5.0;     // lip overhang past the hole on every side
lip_t        = 2.0;     // lip thickness
$fn = 48;

depth = (part == "test") ? 3.0 : cover_t;

bx = hole_x - 2 * body_gap;
by = hole_y - 2 * body_gap;

module rrect(x, y, r, h) {
    linear_extrude(h)
        offset(r = r) square([x - 2 * r, y - 2 * r], center = true);
}

// Body plus ribs, built from the lip face (z = 0) downward as +z,
// because it prints lip-down.
module body() {
    difference() {
        union() {
            // shell outer, with a lead-in chamfer at the free end
            hull() {
                rrect(bx, by, corner_r, depth - lead_in);
                translate([0, 0, depth - lead_in])
                    rrect(bx - 2 * lead_in, by - 2 * lead_in, max(corner_r - lead_in, 0.01), lead_in);
            }
            ribs();
        }
        // hollow it out, open at the free end
        translate([0, 0, 0.01])
            rrect(bx - 2 * wall, by - 2 * wall, max(corner_r - wall, 0.5), depth + 1);
    }
}

module rib(len_along) {
    // rib on +x face; stands `body_gap + interference` past the body wall
    h = body_gap + interference;
    for (i = [1 : ribs_per_side]) {
        pos = -len_along / 2 + i * len_along / (ribs_per_side + 1);
        hull() {
            translate([0, pos - rib_w / 2, 0]) cube([h + 0.5, rib_w, depth - lead_in]);
            translate([0, pos - rib_w / 2, depth - 0.01]) cube([0.5, rib_w, 0.01]);
        }
    }
}

module ribs() {
    translate([ bx / 2 - 0.5, 0, 0])                  rib(by - 4 * corner_r);
    translate([-bx / 2 + 0.5, 0, 0]) mirror([1, 0, 0]) rib(by - 4 * corner_r);
    translate([0,  by / 2 - 0.5, 0]) rotate(90)                  rib(bx - 4 * corner_r);
    translate([0, -by / 2 + 0.5, 0]) rotate(90) mirror([1, 0, 0]) rib(bx - 4 * corner_r);
}

module lip() {
    lx = hole_x + 2 * lip_over;
    ly = hole_y + 2 * lip_over;
    difference() {
        translate([0, 0, -lip_t]) rrect(lx, ly, 3, lip_t);
        // small arrow on the bed face (top of the plug when installed)
        // pointing along the 58 mm side, so it goes in the right way round
        translate([0, ly / 2 - 9, -lip_t - 0.01])
            linear_extrude(0.6)
                polygon([[0, 5], [-4, 0], [-1.5, 0], [-1.5, -6], [1.5, -6], [1.5, 0], [4, 0]]);
    }
}

// Lip face on the bed: lip spans z = 0..lip_t, body above it.
translate([0, 0, lip_t]) {
    lip();
    body();
}
