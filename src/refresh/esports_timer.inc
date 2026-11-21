/* Timestamp pairs can overlap the existing pass-level TIME_ELAPSED queries.
 * Never request a result before the driver's availability flag is set. */
static struct {
    bool probed, supported, open;
    GLuint query[8];
    unsigned next, epoch[4];
    void (APIENTRYP stamp)(GLuint, GLenum);
    void (APIENTRYP result)(GLuint, GLenum, uint64_t *);
} esports_gpu;

static void esports_gpu_reset(void)
{
    if (esports_gpu.supported)
        qglDeleteQueries(8, esports_gpu.query);
    memset(&esports_gpu, 0, sizeof(esports_gpu));
}

static void esports_gpu_begin(unsigned epoch)
{
    if (!epoch) {
        if (esports_gpu.probed) esports_gpu_reset();
        return;
    }
    if (!esports_gpu.probed) {
        esports_gpu.probed = true;
        bool es = gl_config.ver_es != 0;
        if (!qglGenQueries || !qglGetQueryObjectuiv ||
            !(es ? GL_HasExtension_("GL_EXT_disjoint_timer_query") :
                   gl_config.ver_gl >= QGL_VER(3,3) || GL_HasExtension_("GL_ARB_timer_query")))
            return;
        esports_gpu.stamp = vid->get_proc_addr(es ? "glQueryCounterEXT" : "glQueryCounter");
        esports_gpu.result = vid->get_proc_addr(es ? "glGetQueryObjectui64vEXT" : "glGetQueryObjectui64v");
        void (APIENTRYP bits)(GLenum, GLenum, GLint *) =
            vid->get_proc_addr(es ? "glGetQueryivEXT" : "glGetQueryiv");
        GLint precision = 0;
        if (bits) bits(0x8E28 /* TIMESTAMP */, 0x8864 /* QUERY_COUNTER_BITS */, &precision);
        if (!precision || !esports_gpu.stamp || !esports_gpu.result) return;
        qglGenQueries(8, esports_gpu.query);
        esports_gpu.supported = true;
    }
    if (!esports_gpu.supported) return;
    if (gl_config.ver_es) {
        GLint disjoint = 0;
        qglGetIntegerv(0x8FBB /* GPU_DISJOINT_EXT */, &disjoint);
        if (disjoint) {
            esports_gpu_reset();
            return;
        }
    }
    unsigned slot = esports_gpu.next;
    if (esports_gpu.epoch[slot]) {
        GLuint available = 0;
        qglGetQueryObjectuiv(esports_gpu.query[2 * slot + 1], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available) return;
        if (esports_gpu.epoch[slot] == epoch) {
            uint64_t start, end;
            esports_gpu.result(esports_gpu.query[2 * slot], GL_QUERY_RESULT, &start);
            esports_gpu.result(esports_gpu.query[2 * slot + 1], GL_QUERY_RESULT, &end);
            if (end >= start) CL_EsportsGpu((end - start) / 1000000.0);
        }
    }
    esports_gpu.stamp(esports_gpu.query[2 * slot], 0x8E28);
    esports_gpu.epoch[slot] = epoch;
    esports_gpu.open = true;
}

static void esports_gpu_end(void)
{
    if (!esports_gpu.open) return;
    esports_gpu.stamp(esports_gpu.query[2 * esports_gpu.next + 1], 0x8E28);
    esports_gpu.next = (esports_gpu.next + 1) % 4;
    esports_gpu.open = false;
}
