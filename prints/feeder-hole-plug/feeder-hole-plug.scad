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
// v4 (12-15): back reaches the hole edge again, with a 33.5 x 5 mm notch for the
// rim mount, 15 mm (less clearance) from the tank's right end.
// Lip: 5 mm left/right, 7 mm on the arrow side, none on the back.
//
// Too loose -> raise interference by 0.1. Won't go in -> lower it by 0.1.
// The hole's corners: if they are rounded more than corner_r, raise corner_r.

part         = "plug";  // "plug" or "test"

hole_x       = 57.0;    // opening, short side (mm)
hole_y       = 58.0;    // opening, long side (mm)
cover_t      = 7.5;     // cover thickness = plug depth, sits flush underneath

body_gap     = 0.15;    // body is this much under the hole on each side
interference = 0.20;    // ribs stand this far past the hole edge on each side (0.30 was slightly tight, 12-12)
rib_w        = 2.0;     // rib width along the wall
ribs_per_side = 3;
corner_r     = 1.5;     // body corner radius (clears a sharp or slightly rounded hole corner)
lead_in      = 1.0;     // chamfer at the bottom of body and ribs so it starts easily

wall         = 5.0;     // sleeve wall; 2.4 was too flimsy to hold securely (12-12)
lip_side     = 5.0;     // lip overhang on the left and right
lip_front    = 7.0;     // arrow side (+y); was 5, user asked +2 mm (12-12)
lip_back     = 0.0;     // side opposite the arrow (-y); was 5, user asked 5 mm shorter (12-12)
back_inset   = 0.0;     // v4: back reaches the hole edge again; only the mount notch is cut
mount_w      = 32.5;    // rim mount width (user, 12-15)
mount_gap    = 15.0;    // hole end -> mount, measured on the tank's RIGHT (facing the front glass)
mount_depth  = 5.0;     // how far the mount reaches into the hole from the back edge
notch_clear  = 0.5;     // clearance each side of the mount
// (v3 value was:)
v3_back_inset = 5.0;     // v3 (12-15): back of plug (and lip) stops 5 mm short of the hole's back edge,
                        // leaving room for a mount on the rim; no ribs on that face
lip_r        = 3.0;     // lip corner radius where there is overhang
lip_t        = 2.0;     // lip thickness
$fn = 48;

depth = (part == "test") ? 3.0 : cover_t;

bx = hole_x - 2 * body_gap;
by = hole_y - back_inset - 2 * body_gap;
by_shift = back_inset / 2;   // body is pushed toward the front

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
    if (back_inset <= 0)
        translate([0, -by / 2 + 0.5, 0]) rotate(90) mirror([1, 0, 0]) rib(bx - 4 * corner_r);
}

module lip() {
    x0 = -hole_x / 2 - lip_side;  x1 = hole_x / 2 + lip_side;
    y0 = -hole_y / 2 + back_inset - lip_back;  y1 = hole_y / 2 + lip_front;
    difference() {
        translate([0, 0, -lip_t]) linear_extrude(lip_t) hull() {
            // rounded front corners; the back corners stay square when there
            // is no back overhang, so the lip edge lines up with the hole edge
            for (x = [x0 + lip_r, x1 - lip_r]) translate([x, y1 - lip_r]) circle(r = lip_r);
            for (x = [x0, x1 - 0.01]) translate([x, y0]) square(0.01);
            if (lip_back >= lip_r)
                for (x = [x0 + lip_r, x1 - lip_r]) translate([x, y0 + lip_r]) circle(r = lip_r);
        }
        // arrow on the bed face (top of the plug when installed), pointing
        // to the front: the long lip side
        translate([0, y1 - 11, -lip_t - 0.01])
            linear_extrude(0.6)
                polygon([[0, 5], [-4, 0], [-1.5, 0], [-1.5, -6], [1.5, -6], [1.5, 0], [4, 0]]);
    }
}

// Notch for the rim mount, on the back (-y) edge. Viewed from the front glass,
// the arrow points at you and the tank's right is the plug's -x end.
nx0 = -hole_x / 2 + mount_gap - notch_clear;
nx1 = nx0 + mount_w + 2 * notch_clear;
ny1 = -hole_y / 2 + mount_depth;

// Lip face on the bed: lip spans z = 0..lip_t, body above it.
translate([0, 0, lip_t]) difference() {
    union() {
        lip();
        translate([0, by_shift, 0]) body();
        // solid wall behind the notch so it is not a paper-thin skin
        translate([nx0 - 2, ny1, 0]) cube([nx1 - nx0 + 4, 3, depth]);
    }
    translate([nx0, -hole_y / 2 - lip_back - 1, -lip_t - 1])
        cube([nx1 - nx0, ny1 + hole_y / 2 + lip_back + 1, depth + lip_t + 2]);
}
