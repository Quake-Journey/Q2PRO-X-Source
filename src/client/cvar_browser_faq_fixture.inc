/* Commands driven by the isolated native browser qualification runner. */
static void cbf_pointer(int x, int y)
{
    int w = scr_present.width ? scr_present.width : r_config.width;
    int h = scr_present.height ? scr_present.height : r_config.height;
    CB_MouseEvent(scr_present.x + (x*w + cb_hud_w-1)/cb_hud_w,
                  scr_present.y + (y*h + cb_hud_h-1)/cb_hud_h);
}

static void cbf_click(int x, int y)
{
    cbf_pointer(x,y);
    CB_KeyEvent(K_MOUSE1,true);
    CB_KeyEvent(K_MOUSE1,false);
}

static char cbf_clipboard[4096];
static void cbf_copy_capture(const char *s) { Q_strlcpy(cbf_clipboard,s,sizeof(cbf_clipboard)); }
static void cbf_pick_unused(const char *name, int kind) { (void)name; (void)kind; }

static void cbf_faq(void)
{
    const char *op = Cmd_Argv(2), *arg = Cmd_Argv(3);
    if (!strcmp(op,"next")) {
        Cbuf_AddText(&cmd_buffer, va("exec faqstep%u.cfg\n", (unsigned)atoi(arg)));
        return;
    }
    if (!strcmp(op,"alias")) {
        char alias[128];
        size_t len=0;
        while (*arg && len+1<sizeof(alias)) alias[len++]=Q2PROX_Cp1251FromCodepoint(UTF8_ReadCodePoint(&arg));
        alias[len]=0;
        bool matched=Q2PROX_QuickAlias_Try(alias);
        Com_Printf("FAQ_ALIAS matched=%d input_bytes=%zu cp_bytes=%zu first=%02x\n", matched,
                   strlen(Cmd_Argv(3)),strlen(alias),(unsigned char)alias[1]);
        return;
    }
    if (!cb_visible) { Com_Printf("FAQ_STATE closed\n"); return; }
    if (!strcmp(op,"min")) { cb_user_w=CB_MIN_W; cb_user_h=CB_MIN_H; }
    else if (!strcmp(op,"tabs")) {
        int failures=0;
        for (int i=0; i<CB_VIEW_COUNT; i++) {
            int x=cb_tab_x[i], y=cb_tab_y[i];
            if (x<cb_win_x || x+cb_tab_w[i]>cb_win_x+cb_win_w ||
                y<cb_search_y+CB_SEARCH_H || y+cb_tab_h[i]>cb_list_y) failures++;
            cbf_click(x+2,y+2);
            if (cb_view_kind!=i) failures++;
        }
        Com_Printf("FAQ_TABS tabs=%d failures=%d window=%dx%d\n",CB_VIEW_COUNT,failures,cb_win_w,cb_win_h);
    } else if (!strcmp(op,"tab")) {
        cb_view_kind_t view;
        if (cb_view_from_name(arg,&view)) cbf_click(cb_tab_x[view]+2,cb_tab_y[view]+2);
    } else if (!strcmp(op,"search")) cbf_set_search(arg);
    else if (!strcmp(op,"select")) {
        for (int i=0; i<cb_num_sorted; i++)
            if (!strcmp(cb_row_stable_id(i),arg)) { cb_selected=i; cb_clamp_scroll(); break; }
    } else if (!strcmp(op,"rows")) {
        for (int i=0; i<cb_num_sorted; i++) {
            const cb_cmd_row_t *r=cb_command_row_at(i);
            if (r && r->type==CB_CMD_ROW_GROUP) Com_Printf("FAQ_GROUP %d\n",r->data);
            else Com_Printf("FAQ_ROW %s\n",cb_row_stable_id(i));
        }
    } else if (!strcmp(op,"lang")) {
        bool ru=!strcmp(arg,"ru");
        cbf_click((ru?cb_lang_ru_x:cb_lang_en_x)+2,(ru?cb_lang_ru_y:cb_lang_en_y)+2);
    } else if (!strcmp(op,"group")) {
        int group=atoi(arg);
        for (int i=0; i<cb_cmd_rows_count;i++)
            if (cb_cmd_rows[i].type==CB_CMD_ROW_GROUP && cb_cmd_rows[i].data==group) {
                cb_scroll=i;
                cbf_click(cb_list_x+3,cb_list_y+2);
                break;
            }
    } else if (!strcmp(op,"keys")) {
        CB_KeyEvent(K_ENTER,true); CB_KeyEvent(K_TAB,true);
    } else if (!strcmp(op,"double")) {
        int y=cb_list_y+(cb_selected-cb_scroll)*CB_ROW_H+2;
        cbf_click(cb_list_x+3*CB_FONT_W,y); cbf_click(cb_list_x+3*CB_FONT_W,y);
    } else if (!strcmp(op,"bottom")) {
        cbf_pointer(cb_detail_x+2,cb_detail_y+2);
        for (int i=0;i<500;i++) CB_KeyEvent(K_MWHEELDOWN,true);
    } else if (!strcmp(op,"bar")) {
        int x=cb_detail_x+cb_detail_w-2;
        cbf_pointer(x,cb_detail_y+3);
        CB_KeyEvent(K_MOUSE1,true);
        cbf_pointer(x,cb_detail_y+cb_detail_pane_h);
        CB_KeyEvent(K_MOUSE1,false);
    } else if (!strcmp(op,"link")) {
        for (int i=0;i<cb_faq_hit_count;i++) if (!strcmp(cb_faq_hits[i].name,arg)) {
            cbf_click(cb_faq_hits[i].left+1,cb_faq_hits[i].top+1);
            Com_Printf("FAQ_LINK clicked=%s\n",arg); break;
        }
    } else if (!strcmp(op,"copy")) {
        cb_capture_clipboard=cbf_copy_capture;
        cbf_clipboard[0]=0;
        if (!strcmp(arg,"part")) {
            for (int i=0;i<cb_frag_count;i++) {
                const cb_frag_t *f=&cb_frags[i];
                if (f->y<cb_detail_y || f->y+CB_ROW_H>cb_detail_y+cb_detail_pane_h || f->glyph_count<4) continue;
                cbf_pointer(f->x+1,f->y+1);
                CB_KeyEvent(K_MOUSE1,true);
                cbf_pointer(f->x+CB_ADVANCE_W*3,f->y+1);
                CB_KeyEvent(K_MOUSE1,false);
                Key_Event(K_CTRL,true,cls.realtime);
                CB_KeyEvent('c',true);
                Key_Event(K_CTRL,false,cls.realtime);
                break;
            }
        } else if (!strcmp(arg,"ctrl")) {
            Key_Event(K_CTRL,true,cls.realtime);
            CB_KeyEvent('c',true);
            Key_Event(K_CTRL,false,cls.realtime);
        } else cbf_click(cb_copy_x+2,cb_copy_y+2);
        cb_capture_clipboard=NULL;
        uint32_t hash=2166136261u;
        for (const unsigned char *c=(const unsigned char *)cbf_clipboard; *c; c++) hash=(hash^*c)*16777619u;
        Com_Printf("FAQ_COPY bytes=%zu hash=%08x\n",strlen(cbf_clipboard),hash);
    } else if (!strcmp(op,"pick")) CB_PickForMenu(cbf_pick_unused);
    else if (!strcmp(op,"frags")) {
        for (int i=0;i<cb_frag_count;i++)
            if (cb_frags[i].y+CB_ROW_H>cb_detail_y && cb_frags[i].y<cb_detail_y+cb_detail_pane_h)
                Com_Printf("FAQ_FRAG %s\n",cb_frags[i].text);
    }
    Com_Printf("FAQ_STATE view=%s rows=%d leaves=%d/%d selected=%s ru=%d scroll=%d/%d exec=%d favorite=%d dest=%d glyphmiss=%d\n",
               cb_view_name(cb_view_kind),cb_num_sorted,cb_cmd_leaf_shown,cb_cmd_leaf_total,
               cb_row_stable_id(cb_selected),cb_lang_is_ru(),cb_detail_scroll_px,
               max(0,cb_detail_content_h+2*CB_PAD-cb_detail_pane_h),cb_exec_visible,
               cb_fav_visible,cls.key_dest,cb_missing_count);
}
