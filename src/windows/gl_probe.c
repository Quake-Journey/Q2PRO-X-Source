/* Isolated WGL compiler test. No engine startup, config, audio or visible UI in
 * the child. Parent never waits for GL; timeout/exit is polled each frame. */
#include "client.h"
#include "system/gl_probe.h"
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/wglext.h>

static struct {
    HANDLE mapping, process, job;
    gl_probe_request_t *data;
    ULONGLONG started;
} probe;

int Sys_GLProbePixelFormat(void)
{
    return GetPixelFormat(wglGetCurrentDC());
}

void Sys_GLProbeStop(void)
{
    /* Closing our kill-on-close job also handles a hung driver worker. */
    if (probe.job) CloseHandle(probe.job);
    if (probe.process) CloseHandle(probe.process);
    if (probe.data) UnmapViewOfFile(probe.data);
    if (probe.mapping) CloseHandle(probe.mapping);
    memset(&probe, 0, sizeof(probe));
}

bool Sys_GLProbeStart(const gl_probe_request_t *request)
{
    Sys_GLProbeStop();
    if (request->bytes < sizeof(*request) || request->bytes > GLPROBE_DATA_MAX)
        return false;
    WCHAR name[128], exe[MAX_OSPATH], command[MAX_OSPATH + 200];
    LARGE_INTEGER ticks;
    QueryPerformanceCounter(&ticks);
    _snwprintf(name, q_countof(name), L"Local\\Q2PROX_Tess_%lu_%llu",
               GetCurrentProcessId(), (unsigned long long)ticks.QuadPart);
    probe.mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE,
                                      0, request->bytes, name);
    if (!probe.mapping || GetLastError() == ERROR_ALREADY_EXISTS) goto fail;
    probe.data = MapViewOfFile(probe.mapping, FILE_MAP_ALL_ACCESS, 0, 0, request->bytes);
    if (!probe.data) goto fail;
    memcpy(probe.data, request, request->bytes);
    probe.data->pixel_format = Sys_GLProbePixelFormat();
    MONITORINFO mi = { .cbSize = sizeof(mi) };
    if (GetMonitorInfoW(MonitorFromWindow(win.wnd, MONITOR_DEFAULTTONEAREST), &mi)) {
        probe.data->x = mi.rcMonitor.left + 8;
        probe.data->y = mi.rcMonitor.top + 8;
    }
    DWORD length = GetModuleFileNameW(NULL, exe, q_countof(exe));
    if (!length || length >= q_countof(exe)) goto fail;
    _snwprintf(command, q_countof(command), L"\"%ls\" -q2prox-tess-probe \"%ls\"", exe, name);
    probe.job = CreateJobObjectW(NULL, NULL);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits = {0};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!probe.job || !SetInformationJobObject(probe.job, JobObjectExtendedLimitInformation,
                                               &limits, sizeof(limits))) goto fail;
    STARTUPINFOW si = { .cb = sizeof(si), .dwFlags = STARTF_USESHOWWINDOW, .wShowWindow = SW_HIDE };
    PROCESS_INFORMATION pi = {0};
    if (!CreateProcessW(exe, command, NULL, NULL, FALSE,
                        CREATE_NO_WINDOW | CREATE_SUSPENDED | BELOW_NORMAL_PRIORITY_CLASS,
                        NULL, NULL, &si, &pi)) goto fail;
    probe.process = pi.hProcess;
    if (!AssignProcessToJobObject(probe.job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        goto fail;
    }
    probe.started = GetTickCount64();
    if (ResumeThread(pi.hThread) == (DWORD)-1) {
        CloseHandle(pi.hThread);
        goto fail;
    }
    CloseHandle(pi.hThread);
    Com_DPrintf("Tessellation probe child: pid=%lu\n", pi.dwProcessId);
    return true;
fail:
    Sys_GLProbeStop();
    return false;
}

int Sys_GLProbePoll(char *reason, size_t size)
{
    if (!probe.process) { Q_strlcpy(reason, "probe_not_running", size); return -1; }
    DWORD wait = WaitForSingleObject(probe.process, 0);
    if (wait == WAIT_TIMEOUT && GetTickCount64() - probe.started < 30000)
        return 0;
    DWORD code = 1;
    bool done = wait == WAIT_OBJECT_0 && GetExitCodeProcess(probe.process, &code);
    if (!done)
        Q_strlcpy(reason, wait == WAIT_TIMEOUT ? "probe_timeout" : "probe_wait_failed", size);
    else if (code)
        Q_snprintf(reason, size, "%s_0x%08lx: %.512s",
                   code >= 0x80000000u ? "probe_crashed" :
                   (code == 20 || code == 21) ? "probe_rejected" : "probe_setup_failed",
                   code, probe.data->diagnostic);
    else
        Q_strlcpy(reason, "probe_pass", size);
    Sys_GLProbeStop();
    return done && code == 0 ? 1 : -1;
}

/* Child functions deliberately use CRT/Win32 only: no Com_Error, Z allocator,
 * renderer globals, crash handler, logfile, imports or saved user settings. */
static int child_test(gl_probe_request_t *r)
{
    WNDCLASSW wc = { .style = CS_OWNDC, .lpfnWndProc = DefWindowProcW,
                    .hInstance = GetModuleHandleW(NULL), .lpszClassName = L"Q2PROX_TessProbe" };
    if (!RegisterClassW(&wc)) return 10;
    HWND wnd = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, wc.lpszClassName,
                  L"", WS_POPUP, r->x, r->y, 1, 1, NULL, NULL, wc.hInstance, NULL);
    if (!wnd) return 11;
    HDC dc = GetDC(wnd);
    PIXELFORMATDESCRIPTOR pfd;
    if (!DescribePixelFormat(dc, r->pixel_format, sizeof(pfd), &pfd)
        || !SetPixelFormat(dc, r->pixel_format, &pfd)) return 12;
    HGLRC bootstrap = wglCreateContext(dc);
    if (!bootstrap || !wglMakeCurrent(dc, bootstrap)) return 13;
    PFNWGLCREATECONTEXTATTRIBSARBPROC make =
        (void *)wglGetProcAddress("wglCreateContextAttribsARB");
    if (!make) return 14;
    int attribs[] = {WGL_CONTEXT_MAJOR_VERSION_ARB,r->major,
        WGL_CONTEXT_MINOR_VERSION_ARB,r->minor,
        WGL_CONTEXT_PROFILE_MASK_ARB,r->profile ? r->profile : WGL_CONTEXT_COMPATIBILITY_PROFILE_BIT_ARB,
        WGL_CONTEXT_FLAGS_ARB,
            ((r->flags & GL_CONTEXT_FLAG_FORWARD_COMPATIBLE_BIT) ? WGL_CONTEXT_FORWARD_COMPATIBLE_BIT_ARB : 0)
            | ((r->flags & GL_CONTEXT_FLAG_DEBUG_BIT) ? WGL_CONTEXT_DEBUG_BIT_ARB : 0),0};
    HGLRC context = make(dc, NULL, attribs);
    if (!context || !wglMakeCurrent(dc, context)) return 15;
    wglDeleteContext(bootstrap);
    GLenum strings[] = {GL_VENDOR,GL_RENDERER,GL_VERSION,GL_SHADING_LANGUAGE_VERSION};
    for (int i=0;i<4;i++) {
        const char *s=(const char *)glGetString(strings[i]);
        if (!s || strcmp(s,r->identity[i])) {
            snprintf(r->diagnostic,sizeof(r->diagnostic),"GPU/context identity mismatch at %d",i);
            return 16;
        }
    }
#define LOAD(type, name) type name=(void *)wglGetProcAddress("gl" #name); if (!name) return 17
    LOAD(PFNGLCREATESHADERPROC,CreateShader);
    LOAD(PFNGLSHADERSOURCEPROC,ShaderSource);
    LOAD(PFNGLCOMPILESHADERPROC,CompileShader);
    LOAD(PFNGLGETSHADERIVPROC,GetShaderiv);
    LOAD(PFNGLGETSHADERINFOLOGPROC,GetShaderInfoLog);
    LOAD(PFNGLDELETESHADERPROC,DeleteShader);
    LOAD(PFNGLCREATEPROGRAMPROC,CreateProgram);
    LOAD(PFNGLATTACHSHADERPROC,AttachShader);
    LOAD(PFNGLBINDATTRIBLOCATIONPROC,BindAttribLocation);
    LOAD(PFNGLBINDFRAGDATALOCATIONPROC,BindFragDataLocation);
    LOAD(PFNGLLINKPROGRAMPROC,LinkProgram);
    LOAD(PFNGLGETPROGRAMIVPROC,GetProgramiv);
    LOAD(PFNGLGETPROGRAMINFOLOGPROC,GetProgramInfoLog);
    LOAD(PFNGLDELETEPROGRAMPROC,DeleteProgram);
    PFNGLPROGRAMPARAMETERIPROC ProgramParameteri = (void *)wglGetProcAddress("glProgramParameteri");
    PFNGLMAXSHADERCOMPILERTHREADSARBPROC compiler_threads =
        (void *)wglGetProcAddress("glMaxShaderCompilerThreadsARB");
    if (!compiler_threads)
        compiler_threads = (void *)wglGetProcAddress("glMaxShaderCompilerThreadsKHR");
    if (compiler_threads) compiler_threads(1);
#undef LOAD
    const GLenum stages[]={GL_VERTEX_SHADER,GL_TESS_CONTROL_SHADER,GL_TESS_EVALUATION_SHADER,GL_FRAGMENT_SHADER};
    const char *attrs[]={"a_base_pos","a_tc","a_lmtc","a_face_normal","a_shape_meta","a_color","a_surfmat_face_id"};
    for (unsigned n=0;n<r->count;n++) {
        GLuint shaders[4]={0},program=CreateProgram();
        if (!program) return 18;
        for (int i=0;i<4;i++) {
            gl_probe_program_t *p=&r->program[n];
            const char *source=(const char *)r+p->offset[i];
            GLint length=p->length[i], ok=0;
            shaders[i]=CreateShader(stages[i]);
            if (!shaders[i]) return 19;
            snprintf(r->diagnostic,sizeof(r->diagnostic),"program %u stage %d",n,i);
            ShaderSource(shaders[i],1,&source,&length);
            CompileShader(shaders[i]);
            GetShaderiv(shaders[i],GL_COMPILE_STATUS,&ok);
            if (!ok) {
                GetShaderInfoLog(shaders[i],sizeof(r->diagnostic),NULL,r->diagnostic);
                return 20;
            }
            AttachShader(program,shaders[i]);
        }
        for (int a=0;a<7;a++) BindAttribLocation(program,a,attrs[a]);
        BindFragDataLocation(program,0,"o_color");
        BindFragDataLocation(program,1,"o_bloom");
        BindFragDataLocation(program,2,"o_packed_depth");
        if (ProgramParameteri) ProgramParameteri(program,GL_PROGRAM_BINARY_RETRIEVABLE_HINT,GL_TRUE);
        snprintf(r->diagnostic,sizeof(r->diagnostic),"program %u link",n);
        LinkProgram(program);
        GLint linked=0;
        GetProgramiv(program,GL_LINK_STATUS,&linked);
        if (!linked) {
            GetProgramInfoLog(program,sizeof(r->diagnostic),NULL,r->diagnostic);
            return 21;
        }
        DeleteProgram(program);
        for(int i=0;i<4;i++) DeleteShader(shaders[i]);
    }
    glFinish();
    wglMakeCurrent(NULL,NULL);wglDeleteContext(context);ReleaseDC(wnd,dc);DestroyWindow(wnd);
    return 0;
}

int Sys_GLProbeChildMain(const char *mapping_name)
{
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    HANDLE mapping=OpenFileMappingA(FILE_MAP_ALL_ACCESS,FALSE,mapping_name);
    if (!mapping) return 2;
    gl_probe_request_t *r=MapViewOfFile(mapping,FILE_MAP_ALL_ACCESS,0,0,0);
    if (!r) return 3;
    MEMORY_BASIC_INFORMATION info;
    if (!VirtualQuery(r,&info,sizeof(info)) || r->magic!=GLPROBE_MAGIC
        || r->version!=GLPROBE_VERSION || r->bytes<sizeof(*r)
        || r->bytes>GLPROBE_DATA_MAX || r->bytes>info.RegionSize
        || !r->count || r->count>GLPROBE_PROGRAMS) return 4;
    for(int i=0;i<4;i++) if (!memchr(r->identity[i],0,sizeof(r->identity[i]))) return 5;
    for(unsigned p=0;p<r->count;p++) for(int s=0;s<4;s++) {
        uint32_t off=r->program[p].offset[s],len=r->program[p].length[s];
        if (off<sizeof(*r) || off>r->bytes || !len || len>r->bytes-off) return 6;
    }
    int result=child_test(r);
    UnmapViewOfFile(r);CloseHandle(mapping);
    return result;
}
