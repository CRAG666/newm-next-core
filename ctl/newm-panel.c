#include <errno.h>
#include <json.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>

/*
 * Lock screen and launcher to be run in a terminal, used as long as there is no desktop shell providing them. Everything is
 * known and done by newm, see src/newm/ipc.c for the protocol of NEWM_SOCKET.
 */
#define MAX_INPUT 256
#define MAX_SUGGESTIONS 10

static const char* const title[] = {
    " _ __   _____      ___ __ ___  ",
    "| '_ \\ / _ \\ \\ /\\ / / '_ ` _ \\ ",
    "| | | |  __/\\ V  V /| | | | | |",
    "|_| |_|\\___| \\_/\\_/ |_| |_| |_|"
};

struct suggestion {
    const char* title, *command;
    int score;
};

static FILE* server;
static struct termios terminal;
static volatile sig_atomic_t resized = 0;

static char input[MAX_INPUT + 1];
static size_t input_size = 0;

/* Lock */
static struct json_object* request = NULL;
static size_t selected_user = 0;

/* Launcher */
static struct json_object* launcher = NULL;
static struct suggestion suggestions[MAX_SUGGESTIONS];
static size_t n_suggestions = 0;

static void clear_input(void){
    explicit_bzero(input, sizeof(input));
    input_size = 0;
}

static void send_message(struct json_object* message){
    fprintf(server, "%s\n", json_object_to_json_string_ext(message, JSON_C_TO_STRING_PLAIN));
    fflush(server);
    json_object_put(message);
}

static void send_command(const char* command, const char* argument){
    struct json_object* message = json_object_new_object();
    json_object_object_add(message, "cmd", json_object_new_string(command));
    if(argument) json_object_object_add(message, "arg", json_object_new_string(argument));
    send_message(message);
}

static const char* get(struct json_object* object, const char* key){
    const char* value = json_object_get_string(json_object_object_get(object, key));
    return value ? value : "";
}

/*
 * Screen
 */
static int width(const char* text){
    int width = 0;
    for(; *text; text++) width += (*text & 0xc0) != 0x80;
    return width;
}

static void centered(const char* text, int columns){
    int space = (columns - width(text)) / 2;
    printf("%*s%s\r\n", space > 0 ? space : 0, "", text);
}

static int start_screen(void){
    struct winsize size;
    int columns = ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) || !size.ws_col ? 80 : size.ws_col;
    printf("\033[2J\033[H\r\n\r\n");
    for(size_t i=0; i<sizeof(title) / sizeof(title[0]); i++) centered(title[i], columns);
    printf("\r\n\r\n");
    return columns;
}

static bool wants_user(void){
    return !strcmp(get(request, "kind"), "auth_request_user");
}

static void render_lock(void){
    int columns = start_screen();
    if(!request){
        centered("-", columns);
    }else if(wants_user()){
        struct json_object* users = json_object_object_get(request, "users");
        for(size_t i=0; i<json_object_array_length(users); i++){
            char user[MAX_INPUT];
            snprintf(user, sizeof(user), i == selected_user ? "> %s <" : "%s", json_object_get_string(json_object_array_get_idx(users, i)));
            centered(user, columns);
        }
    }else{
        char dots[MAX_INPUT + 1] = "";
        memset(dots, '*', width(input));
        centered(get(request, "user"), columns);
        printf("\r\n");
        centered(get(request, "message"), columns);
        printf("\r\n");
        centered(dots, columns);
    }
    fflush(stdout);
}

static void render_launcher(void){
    int columns = start_screen();
    struct json_object* shortcuts = json_object_object_get(launcher, "shortcuts");
    if(json_object_is_type(shortcuts, json_type_object)){
        json_object_object_foreach(shortcuts, key, shortcut){
            char text[MAX_INPUT];
            snprintf(text, sizeof(text), "%s  %s", key, json_object_get_string(json_object_array_get_idx(shortcut, 0)));
            centered(text, columns);
        }
    }
    printf("\r\n\r\n    > %s\r\n\r\n", input);
    for(size_t i=0; i<n_suggestions; i++) printf("    %s %s\r\n", i ? " " : "+", suggestions[i].title);
    fflush(stdout);
}

/*
 * Launcher
 */

/* All characters have to be there in this order. The more of them follow each other or start a word, the better */
static int score(const char* text, const char* search){
    int score = 0;
    bool follows = false;
    for(size_t i=0; *search; i++){
        if(!text[i]) return -1;
        if(strncasecmp(&text[i], search, 1)){
            follows = false;
            continue;
        }
        bool starts = i == 0 || strchr(" -_./", text[i - 1]);
        score += 1 + (follows ? 4 : 0) + (starts ? 3 : 0) + (i == 0 ? 2 : 0);
        follows = true;
        search++;
    }
    return score;
}

static void find_suggestions(void){
    n_suggestions = 0;
    struct json_object* entries = json_object_object_get(launcher, "entries");
    if(!input_size || !json_object_is_type(entries, json_type_object)) return;
    json_object_object_foreach(entries, name, command){
        struct suggestion next = { name, json_object_get_string(command), score(name, input) };
        if(next.score < 0) continue;
        size_t at = n_suggestions;
        while(at > 0 && suggestions[at - 1].score < next.score) at--;
        if(at == MAX_SUGGESTIONS) continue;
        if(n_suggestions < MAX_SUGGESTIONS) n_suggestions++;
        memmove(&suggestions[at + 1], &suggestions[at], (n_suggestions - at - 1) * sizeof(struct suggestion));
        suggestions[at] = next;
    }
}

static void launch(const char* command){
    if(command) send_command("launcher", command);
    clear_input();
}

static void type_launcher(char character){
    if(character == '\r'){
        if(n_suggestions) launch(suggestions[0].command);
    }else if(input_size == 1){
        /* Possibly a different configuration since the last time */
        send_command("launcher-entries", NULL);
        char key[] = { character, '\0' };
        struct json_object* shortcuts = json_object_object_get(launcher, "shortcuts");
        struct json_object* shortcut = json_object_is_type(shortcuts, json_type_object) ? json_object_object_get(shortcuts, key) : NULL;
        if(shortcut) launch(json_object_get_string(json_object_array_get_idx(shortcut, 1)));
    }
    find_suggestions();
}

/*
 * Lock
 */
static void type_lock(char character){
    if(!request){
        clear_input();
        return;
    }
    struct json_object* users = wants_user() ? json_object_object_get(request, "users") : NULL;
    size_t n_users = users ? json_object_array_length(users) : 0;
    if(users) clear_input();
    if(character == '\t' && n_users) selected_user = (selected_user + 1) % n_users;
    if(character != '\r' || (users && !n_users)) return;

    struct json_object* message = json_object_new_object(), *reply = json_object_new_object();
    if(users) json_object_object_add(reply, "user", json_object_get(json_object_array_get_idx(users, selected_user)));
    else json_object_object_add(reply, "cred", json_object_new_string(input));
    json_object_object_add(message, "auth", json_object_get(json_object_object_get(request, "id")));
    json_object_object_add(message, "reply", reply);
    send_message(message);
    clear_input();
    json_object_put(request);
    request = NULL;
}

/*
 * Events
 */
static void handle_input(void (*type)(char character)){
    char typed[64];
    ssize_t n = read(STDIN_FILENO, typed, sizeof(typed));
    if(n < 0 && errno == EINTR) return;
    if(n <= 0) exit(EXIT_SUCCESS);
    if(typed[0] == '\033') return; // Arrows and the like
    for(ssize_t i=0; i<n; i++){
        unsigned char character = typed[i];
        if(character == 0x7f || character == '\b'){
            while(input_size > 0 && (input[input_size - 1] & 0xc0) == 0x80) input[--input_size] = '\0';
            if(input_size > 0) input[--input_size] = '\0';
        }else if(character >= ' ' && input_size < MAX_INPUT){
            input[input_size++] = character;
        }
        type(character);
    }
    explicit_bzero(typed, sizeof(typed));
}

static void handle_message(const char* line){
    struct json_object* message = json_tokener_parse(line);
    const char* type = get(message, "type");
    if(!strcmp(type, "auth") || !strcmp(type, "auth_done")){
        clear_input();
        selected_user = 0;
        json_object_put(request);
        request = strcmp(type, "auth") ? NULL : json_object_get(message);
    }else if(!strcmp(type, "result") && !strcmp(get(message, "cmd"), "launcher-entries")){
        n_suggestions = 0;
        json_object_put(launcher);
        launcher = json_tokener_parse(get(message, "msg"));
        find_suggestions();
    }
    json_object_put(message);
}

static void handle_resize(int signal){
    resized = 1;
}

static void restore_terminal(void){
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &terminal);
    printf("\033[?25h\033[2J\033[H");
}

static int connect_server(void){
    const char* path = getenv("NEWM_SOCKET");
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    if(!path || strlen(path) >= sizeof(address.sun_path)) return -1;
    strcpy(address.sun_path, path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if(fd >= 0 && !connect(fd, (struct sockaddr*)&address, sizeof(address))) return fd;
    if(fd >= 0) close(fd);
    return -1;
}

int main(int argc, char** argv){
    bool locks = argc == 2 && !strcmp(argv[1], "lock");
    if(!locks && (argc != 2 || strcmp(argv[1], "launcher"))){
        fprintf(stderr, "Usage: newm-panel lock|launcher\n");
        return EXIT_FAILURE;
    }
    int fd = connect_server();
    server = fd < 0 ? NULL : fdopen(fd, "w");
    FILE* messages = server ? fdopen(dup(fd), "r") : NULL;
    if(!messages){
        fprintf(stderr, "Could not connect to newm, NEWM_SOCKET is not set or not valid\n");
        return EXIT_FAILURE;
    }
    /* Otherwise poll does not know about lines already read */
    setvbuf(messages, NULL, _IONBF, 0);

    if(tcgetattr(STDIN_FILENO, &terminal)){
        perror("newm-panel");
        return EXIT_FAILURE;
    }
    atexit(restore_terminal);
    struct termios raw = terminal;
    cfmakeraw(&raw);
    tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    printf("\033[?25l");
    sigaction(SIGWINCH, &(struct sigaction){ .sa_handler = handle_resize }, NULL);

    if(!locks) send_command("launcher-entries", NULL);
    char* line = NULL;
    size_t capacity = 0;
    struct pollfd sources[] = { { .fd = STDIN_FILENO, .events = POLLIN }, { .fd = fileno(messages), .events = POLLIN } };
    for(bool changed = true;; changed |= resized){
        if(changed && locks) render_lock();
        if(changed && !locks) render_launcher();
        changed = false;
        resized = 0;
        if(poll(sources, 2, -1) < 0) continue;
        if(sources[1].revents){
            if(getline(&line, &capacity, messages) < 0) return EXIT_SUCCESS;
            handle_message(line);
            changed = true;
        }
        if(sources[0].revents){
            handle_input(locks ? type_lock : type_launcher);
            changed = true;
        }
    }
}
