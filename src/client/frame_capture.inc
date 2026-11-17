/* Explicit, bounded diagnostic: store all frames in RAM, export only AFTER
 * sampling stops. Unlike host_speeds/cl_viewbob_trace this never formats or
 * writes a line in the measured interval. Durations are wall time, not CPU
 * utilization or GPU time; render includes presentation/driver waits. */
#define FC_CAP 65536
#define FC_STAGES 8
typedef struct {
    uint64_t us;
    unsigned dt, cpu, stages[FC_STAGES], writes;
    int serverframe, ack, command, state, active, sync, flags, marker;
    vec3_t view, angles, predicted, error;
    float lerp, step;
} frame_capture_row_t;
static struct {
    frame_capture_row_t rows[FC_CAP];
    unsigned count, cpu, stages[FC_STAGES], writes, marker;
    uint64_t first, last, duration;
    char path[MAX_QPATH], next[256], labels[32][48];
} fc;
bool cl_frame_capture_active;

static void CL_FrameCapture_Stop_f(void)
{
    if (!cl_frame_capture_active)
        return;
    cl_frame_capture_active = false;
    qhandle_t file;
    int err = FS_OpenFile(fc.path, &file, FS_MODE_WRITE);
    if (err < 0) {
        Com_Printf("frame_capture: cannot write %s: %s\n", fc.path, Q_ErrorString(err));
        return;
    }
    FS_FPrintf(file, "# frame_capture v1 map=%s rows=%u units=us wall_clock=1 gpu_time=0\n", cl.mapname, fc.count);
    const char *vars[] = {"cl_async", "cl_maxfps", "cl_maxfps_inactive", "cl_laghax",
        "cl_step_smoothing_mode", "cl_predict", "cl_network_god", "vid_vsync",
        "vid_renderer", "vid_geometry", "vid_fullscreen", "gl_driver", "vid_render_scale",
        "cl_avfx", "gl_post_profile", "gl_gpu_timers", "q2prox_config_readonly"};
    for (unsigned i = 0; i < q_countof(vars); i++) {
        cvar_t *v = Cvar_FindVar(vars[i]);
        if (v) FS_FPrintf(file, "# %s=%s\n", vars[i], v->string);
    }
    for (unsigned i = 0; i <= fc.marker; i++)
        FS_FPrintf(file, "# marker %u=%s\n", i, fc.labels[i]);
    FS_FPrintf(file, "t_us,dt_us,client_us,net_us,cmd_us,cfg_us,pre_us,post_us,sound_us,render_us,background_us,cfg_writes,serverframe,ack,command,state,active,sync,pm_flags,marker,x,y,z,pitch,yaw,roll,pred_x,pred_y,pred_z,error_x,error_y,error_z,lerp,step\n");
    for (unsigned i = 0; i < fc.count; i++) {
        const frame_capture_row_t *r = &fc.rows[i];
        FS_FPrintf(file, "%llu,%u,%u", (unsigned long long)(r->us - fc.first), r->dt, r->cpu);
        for (unsigned k = 0; k < FC_STAGES; k++) FS_FPrintf(file, ",%u", r->stages[k]);
        FS_FPrintf(file, ",%u,%d,%d,%d,%d,%d,%d,%d,%d", r->writes, r->serverframe,
            r->ack, r->command, r->state, r->active, r->sync, r->flags, r->marker);
        for (unsigned k = 0; k < 3; k++) FS_FPrintf(file, ",%.4f", r->view[k]);
        for (unsigned k = 0; k < 3; k++) FS_FPrintf(file, ",%.4f", r->angles[k]);
        for (unsigned k = 0; k < 3; k++) FS_FPrintf(file, ",%.4f", r->predicted[k]);
        for (unsigned k = 0; k < 3; k++) FS_FPrintf(file, ",%.4f", r->error[k]);
        FS_FPrintf(file, ",%.6f,%.4f\n", r->lerp, r->step);
    }
    FS_CloseFile(file);
    Com_Printf("frame_capture: saved %u frames to %s\n", fc.count, fc.path);
    if (fc.next[0]) {
        Cbuf_AddText(&cmd_buffer, fc.next);
        Cbuf_AddText(&cmd_buffer, "\n");
    }
}

static void CL_FrameCapture_Start_f(void)
{
    if (cl_frame_capture_active) {
        Com_Printf("frame_capture: already active; use frame_capture_stop first\n");
        return;
    }
    float seconds = Cmd_Argc() >= 2 ? Q_atof(Cmd_Argv(1)) : 0;
    const char *label = Cmd_Argc() >= 3 ? Cmd_Argv(2) : "local";
    if (!(seconds >= 1 && seconds <= 120) || strlen(label) > 24) {
        Com_Printf("Usage: frame_capture <1..120 seconds> [label] [next_command]\n");
        return;
    }
    for (const char *s = label; *s; s++)
        if (!((*s >= 'a' && *s <= 'z') || (*s >= 'A' && *s <= 'Z') ||
              (*s >= '0' && *s <= '9') || *s == '_' || *s == '-')) {
            Com_Printf("frame_capture: label must contain letters, digits, _ or -\n");
            return;
        }
    memset(&fc, 0, sizeof(fc));
    fc.duration = (uint64_t)(seconds * 1000000.0f);
    Q_snprintf(fc.path, sizeof(fc.path), "q2pro-x/diag/frame_%s_%llu.csv", label,
        (unsigned long long)Sys_Microseconds());
    Q_strlcpy(fc.labels[0], "start", sizeof(fc.labels[0]));
    if (Cmd_Argc() >= 4) Q_strlcpy(fc.next, Cmd_Argv(3), sizeof(fc.next));
    Com_Printf("frame_capture: armed %.1fs, max %d frames; starts in active map; file %s\n",
        seconds, FC_CAP, fc.path);
    if (Cvar_VariableInteger("host_speeds") || Cvar_VariableInteger("cl_viewbob_trace") ||
        Cvar_VariableInteger("cl_avfx_freeze_trace"))
        Com_Printf("frame_capture: verbose tracing is ON and may perturb this measurement\n");
    cl_frame_capture_active = true;
}

static void CL_FrameCapture_Mark_f(void)
{
    if (cl_frame_capture_active && fc.marker + 1 < q_countof(fc.labels)) {
        fc.marker++;
        Q_strlcpy(fc.labels[fc.marker], Cmd_Argv(1), sizeof(fc.labels[0]));
    }
}

void CL_FrameCapture_Frame(uint64_t start, bool rendered, const unsigned *stages,
                           unsigned count, unsigned writes)
{
    if (!cl_frame_capture_active || !start) return;
    uint64_t now = Sys_Microseconds();
    fc.cpu += (unsigned)(now - start);
    for (unsigned i = 0; i < count && i < FC_STAGES; i++) fc.stages[i] += stages[i];
    fc.writes += writes;
    if (!rendered) return;
    if (!fc.first) {
        if (cls.state != ca_active) return;
        fc.first = fc.last = now;
    } else {
        frame_capture_row_t *r = &fc.rows[fc.count++];
        r->us = now; r->dt = (unsigned)(now - fc.last); r->cpu = fc.cpu;
        memcpy(r->stages, fc.stages, sizeof(r->stages)); r->writes = fc.writes;
        r->serverframe = cl.frame.number; r->ack = cls.netchan.incoming_acknowledged;
        r->command = cl.cmdNumber; r->state = cls.state; r->active = cls.active;
        r->sync = CL_SyncModeForHostSpeeds(); r->flags = cl.frame.ps.pmove.pm_flags;
        r->marker = fc.marker; r->lerp = cl.lerpfrac; r->step = cl.predicted_step;
        VectorCopy(cl.refdef.vieworg, r->view); VectorCopy(cl.refdef.viewangles, r->angles);
        VectorCopy(cl.predicted_origin, r->predicted); VectorCopy(cl.prediction_error, r->error);
        fc.last = now;
    }
    fc.cpu = fc.writes = 0;
    memset(fc.stages, 0, sizeof(fc.stages));
    if (fc.count == FC_CAP || now - fc.first >= fc.duration) CL_FrameCapture_Stop_f();
}
