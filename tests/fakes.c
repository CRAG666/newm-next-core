/*
 * Takes the place of what must not or cannot happen in a test: Nobody is to be authenticated for real, and every shader
 * compiles on a working system. Definitions of an executable are preferred to those of libraries
 */
#include <GLES3/gl32.h>
#include <dlfcn.h>
#include <security/pam_appl.h>
#include <stdlib.h>
#include <string.h>

#define PASSWORD "right"

static struct pam_conv conversation;

int pam_start(const char* service, const char* user, const struct pam_conv* given, pam_handle_t** handle){
    conversation = *given;
    *handle = NULL;
    return PAM_SUCCESS;
}

int pam_authenticate(pam_handle_t* handle, int flags){
    struct pam_message prompt = { .msg_style = PAM_PROMPT_ECHO_OFF, .msg = "Password: " };
    const struct pam_message* prompts = &prompt;
    struct pam_response* response = NULL;
    int status = conversation.conv(1, &prompts, &response, conversation.appdata_ptr);
    if(status != PAM_SUCCESS) return status;
    status = strcmp(response->resp, PASSWORD) ? PAM_AUTH_ERR : PAM_SUCCESS;
    free(response->resp);
    free(response);
    return status;
}

int pam_acct_mgmt(pam_handle_t* handle, int flags){
    const char* account = getenv("FAKE_ACCOUNT");
    if(account && !strcmp(account, "expired")) return PAM_ACCT_EXPIRED;
    return account && !strcmp(account, "old password") ? PAM_NEW_AUTHTOK_REQD : PAM_SUCCESS;
}

int pam_setcred(pam_handle_t* handle, int flags){ return PAM_SUCCESS; }
int pam_end(pam_handle_t* handle, int status){ return PAM_SUCCESS; }
const char* pam_strerror(pam_handle_t* handle, int status){ return "Fake"; }

void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* strings, const GLint* lengths){
    static PFNGLSHADERSOURCEPROC real;
    if(!real) real = (PFNGLSHADERSOURCEPROC)dlsym(RTLD_NEXT, "glShaderSource");
    const char* broken = getenv("FAKE_BROKEN_SHADER");
    for(GLsizei i=0; broken && i<count; i++) if(strstr(strings[i], broken)){
        real(shader, 1, &(const GLchar*){ "nonsense" }, NULL);
        return;
    }
    real(shader, count, strings, lengths);
}
