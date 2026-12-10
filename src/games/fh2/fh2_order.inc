/* ---------------------------------------------------------------- FH2 car meets: DLAA dispatch order
   Included by hooks.c, after the FH mirror bookkeeping (it uses its descriptor and root-signature tables).
   At car meets FH2 runs a full-screen post pass that reads the scene colour after the resolve but before this
   frame's MV pass. DLAA after the MV pass would then write a picture the game has already used, so such a read
   marks the frame "late" (fh_order_note_scene_read) and the order watch moves DLAA to the resolve. When driving,
   that pass comes after the MV pass and DLAA stays after it (same-frame motion vectors). */

static int fh2_order_live(void) {
    if (engine_state() != ENGINE_FH) return 0;
    const GameProfile *p = game_profile_active();
    return p && p->id && !strcmp(p->id, "fh2");
}

/* Non-indexed draws only (full-screen passes are 3-6 vertex triangles/quads), into a target at least 1280 wide. */
static void fh2_order_note_draw(ListState *s, int indexed, UINT count) {
    if (indexed || count > 6 || !fh_order_watch || fh_in_dlaa || !scene_color || !s->num_rtv || !fh2_order_live()) return;
    const ViewEntry *rt = view_find(s->rtv[0].ptr);
    if (!rt || rt->width < 1280) return;
    FhmRootSig rs;
    if (!fhm_rs_get(s->graphics_rs, &rs)) return;
    for (UINT p = 0; p < 32; ++p) {
        if (!(s->tables_mask & (1u << p))) continue;
        SIZE_T base;
        UINT inc;
        if (!fhm_cpu_for_gpu(s, s->tables[p].ptr, &base, &inc)) continue;
        for (UINT r = 0; r < rs.nranges[p]; ++r)
            for (UINT k = 0; k < rs.r[p][r].count; ++k) {
                FhmDesc d;
                if (fhm_desc_get(base + (SIZE_T)(rs.r[p][r].offset + k) * inc, &d) && d.res && d.res == scene_color) {
                    fh_order_note_scene_read();
                    return;
                }
            }
    }
}
