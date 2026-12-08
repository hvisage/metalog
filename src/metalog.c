#include <config.h>

#define SYSLOG_NAMES 1
#include "metalog.h"
#include "metalog_p.h"
#ifdef WITH_DMALLOC
# include <dmalloc.h>
#endif

static int spawn_recursion = 0;
static int dolog_queue[2];
static bool keep_running = true;
static pcre2_code *re_compressed, *re_conffile;
static pcre2_match_data *pcre_matches;

static void signal_doLog_dequeue(void);
static void add_remote_host(RemoteHost **hosts, const char *name, const char *hostname, const char *port, LogFormat format, int severity_level);
static char *extract_remote_host_name(const char * const keyword, const char *pattern);
static int update_remote_host_field(char **field, const char *value);
static RemoteHost *find_remote_host(RemoteHost **hosts, const char *name);
static RemoteHost* find_or_add_remote_host(const char *name, const char *hostname, const char *port, int format, int severity_level);
static void free_remote_hosts(RemoteHost *remote_hosts_head);
static const char* get_stamp_fmt_for_rfc_format(LogFormat format);
static bool isRemoteHostInConfigBlock(RemoteHost **hosts_list, int num_hosts, RemoteHost *host);
static const char* build_priority_str(const int severity);
static char* build_log_line(const char * const prg, const char * const pid,
                            const char * const info, LogFormat format, const char * const datebuf,
                            const int priority, const int facility, bool print_hostname, bool log_severity);
static void get_hostname(char *hostname, size_t size, bool print_hostname);
static char* handle_rfc3164_format(int pri, const char *datebuf_safe, char *hostname, const char *prg_safe,
                                   const char *pid_safe, const char *info, bool print_hostname);
static char* handle_rfc5424_format(int pri, const char *datebuf_safe, char *hostname, const char *prg_safe,
                                   const char *pid_safe, const char *info, bool print_hostname);
static char* format_log_line(const char *format, ...);
static char* allocate_log_line(size_t size);
static LogFormat translate_log_format(const char * const format);


static int doLog(const char * fmt, ...);

static DataSource *add_data_source(LogLineType type, const char *path, bool required)
{
    DataSource *s;

    /* Find and return duplicate source */
    for (s = data_sources; s; s = s->next_source) {
        if (type == s->type &&
            ((path == NULL && s->path == NULL) ||
             (path != NULL && s->path != NULL && strcmp(path, s->path) == 0))) {
            return s;
        }
    }

    /* Create new source */
    if ((s = wmalloc(sizeof *s)) == NULL ||
        (path && (s->path = wstrdup(path)) == NULL)) {
        return NULL;
    }
    s->type = type;
    s->required = required;
    s->fd = -1;

    /* Link new source into list */
    s->next_source = data_sources;
    return data_sources = s;
}

static void free_data_sources(DataSource **data_sources_head)
{
    while (*data_sources_head) {
        DataSource *node = *data_sources_head;
        *data_sources_head = node->next_source;
        free(node->path);
        free(node);
    }
}

/* Return values:
 *   0 - success
 *  -3 - memory failure
 * <-3 - parse error on specific lines
 *
 * Caller only cares about success; the rest are for developers while debugging
 */
static int parseLine(char * const line, ConfigBlock **cur_block,
                     const ConfigBlock * const default_block,
                     pcre2_code * const re_newblock, pcre2_code * const re_newstmt,
                     pcre2_code * const re_comment, pcre2_code * const re_null)
{
    pcre2_match_data *match_data = pcre2_match_data_create(16, NULL);
    pcre2_code *new_regex;
    char *keyword;
    char *value;
    int line_size;
    int stcount;
    int ret = 0;

    if ((line_size = (int) strlen(line)) <= 0) {
        ret = 0;
        goto free_match_data;
    }
    if (line[line_size - 1] == '\n') {
        if (line_size < 2) {
            ret = 0;
            goto free_match_data;
        }
        line[--line_size] = 0;
    }
    if (pcre2_match(re_null, (PCRE2_SPTR)line, (PCRE2_SIZE)line_size,
                  0, 0, match_data, NULL) >= 0 ||
        pcre2_match(re_comment, (PCRE2_SPTR)line, (PCRE2_SIZE)line_size,
                  0, 0, match_data, NULL) >= 0) {
        ret = 0;
        goto free_match_data;
    }
    if (pcre2_match(re_newblock, (PCRE2_SPTR)line, (PCRE2_SIZE)line_size,
                  0, 0, match_data, NULL) >= 0) {
        ConfigBlock *previous_block = *cur_block;

        if ((*cur_block = wmalloc(sizeof **cur_block)) == NULL) {
            ret = -3;
            goto free_match_data;
        }
        **cur_block = *default_block;
        if (config_blocks == NULL) {
            config_blocks = *cur_block;
        }
        else {
            previous_block->next_block = *cur_block;
        }

        /* create an independent copy of the hosts array */
        if (default_block->hosts != NULL) {
            (*cur_block)->hosts = wmalloc(default_block->num_hosts * sizeof(RemoteHost *));
            if ((*cur_block)->hosts == NULL) {
                ret = -3;
                goto free_match_data;
            }
            memcpy((*cur_block)->hosts, default_block->hosts, default_block->num_hosts * sizeof(RemoteHost *));
            (*cur_block)->num_hosts = default_block->num_hosts;
        } else {
            (*cur_block)->hosts = NULL;
            (*cur_block)->num_hosts = 0;
        }
        ret = 0;
        goto free_match_data;
    }
    if ((stcount =
         pcre2_match(re_newstmt, (PCRE2_SPTR)line, (PCRE2_SIZE)line_size,
                   0, 0, match_data, NULL)) >= 3) {
        PCRE2_SIZE len;
        pcre2_substring_get_bynumber(match_data, 1, (PCRE2_UCHAR **)&keyword, &len);
        pcre2_substring_get_bynumber(match_data, 2, (PCRE2_UCHAR **)&value, &len);
        if (strcasecmp(keyword, "minimum") == 0) {
            (*cur_block)->minimum = atoi(value);
        }
        else if (strcasecmp(keyword, "maximum") == 0) {
            (*cur_block)->maximum = atoi(value);
        }
        else if (strcasecmp(keyword, "facility") == 0) {
            int n = 0;

            if (*value == '*' && value[1] == 0) {
                if ((*cur_block)->facilities != NULL) {
                    free((*cur_block)->facilities);
                }
                (*cur_block)->facilities = NULL;
                (*cur_block)->nb_facilities = 0;
                ret = 0;
                goto free_substring;
            }
            while (facilitynames[n].c_name != NULL &&
                   strcasecmp(facilitynames[n].c_name, value) != 0) {
                n++;
            }
            if (facilitynames[n].c_name == NULL) {
                warn("Unknown facility : [%s]", value);
                ret = -4;
                goto free_substring;
            }
            (*cur_block)->facilities = wrealloc((*cur_block)->facilities,
                                                ((*cur_block)->nb_facilities + 1) *
                                                sizeof(*(*cur_block)->facilities));
            if ((*cur_block)->facilities == NULL) {
                ret = -3;
                goto free_substring;
            }
            (*cur_block)->facilities[(*cur_block)->nb_facilities] =
                LOG_FAC(facilitynames[n].c_val);
            (*cur_block)->nb_facilities++;
        }
        else if (strcasecmp(keyword, "regex") == 0 ||
                   strcasecmp(keyword, "neg_regex") == 0) {
            char *regex;
            RegexWithSign *new_regexeswithsign;

            if ((regex = wstrdup(value)) == NULL) {
                ret = -3;
                goto free_substring;
            }
            if ((new_regexeswithsign =
                 wrealloc((*cur_block)->regexeswithsign,
                          ((*cur_block)->nb_regexes + 1) *
                          sizeof *((*cur_block)->regexeswithsign))) == NULL) {
                free(regex);
                ret = -3;
                goto free_substring;
            }
            (*cur_block)->regexeswithsign = new_regexeswithsign;
            if ((new_regex = wpcre2_compile(regex, PCRE2_CASELESS)) == NULL) {
                free(regex);
                ret = -5;
                goto free_substring;
            }
            else {
                RegexWithSign * const this_regex =
                    &((*cur_block)->regexeswithsign[(*cur_block)->nb_regexes]);

                free(regex);
                if (strcasecmp(keyword, "neg_regex") == 0) {
                    this_regex->sign = REGEX_SIGN_NEGATIVE;
                }
                else {
                    this_regex->sign = REGEX_SIGN_POSITIVE;
                }
                this_regex->regex = new_regex;
            }
            (*cur_block)->nb_regexes++;
        }
        else if (strcasecmp(keyword, "program_regex") == 0 ||
                   strcasecmp(keyword, "program_neg_regex") == 0) {
            char *regex;
            RegexWithSign *new_regexeswithsign;

            if ((regex = wstrdup(value)) == NULL) {
                ret = -3;
                goto free_substring;
            }
            if ((new_regexeswithsign =
                 wrealloc((*cur_block)->program_regexeswithsign,
                          ((*cur_block)->program_nb_regexes + 1) *
                          sizeof *((*cur_block)->program_regexeswithsign)))
                == NULL) {
                free(regex);
                ret = -3;
                goto free_substring;
            }
            (*cur_block)->program_regexeswithsign = new_regexeswithsign;
            if ((new_regex = wpcre2_compile(regex, PCRE2_CASELESS)) == NULL) {
                free(regex);
                ret = -5;
                goto free_substring;
            }
            else {
                free(regex);
                RegexWithSign * const this_regex =
                    &((*cur_block)->program_regexeswithsign
                      [(*cur_block)->program_nb_regexes]);

                if (strcasecmp(keyword, "program_neg_regex") == 0) {
                    this_regex->sign = REGEX_SIGN_NEGATIVE;
                }
                else {
                    this_regex->sign = REGEX_SIGN_POSITIVE;
                }
                this_regex->regex = new_regex;
            }
            (*cur_block)->program_nb_regexes++;
        }
        else if (strcasecmp(keyword, "maxsize") == 0) {
            (*cur_block)->maxsize = (off_t) strtoull(value, NULL, 0);
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->maxsize = (*cur_block)->maxsize;
            }
        }
        else if (strcasecmp(keyword, "maxfiles") == 0) {
                (*cur_block)->maxfiles = atoi(value);
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->maxfiles = (*cur_block)->maxfiles;
            }
        }
        else if (strcasecmp(keyword, "maxtime") == 0) {
            (*cur_block)->maxtime = (time_t) strtoull(value, NULL, 0);
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->maxtime = (*cur_block)->maxtime;
            }
        }
        else if (strcasecmp(keyword, "showrepeats") == 0) {
            (*cur_block)->showrepeats = atoi(value);
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->showrepeats = (*cur_block)->showrepeats;
            }
        }
        else if (strcasecmp(keyword, "perms") == 0) {
            (*cur_block)->perms = (mode_t) strtoul(value, NULL, 8);
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->perms = (*cur_block)->perms;
            }
        }
        else if (strcasecmp(keyword, "configdir") == 0) {
            /* allow only once to avoid recursion */
            if (config_dir != NULL) {
                warnp("Ignore repeated \"configdir\" statement");
            }
            else {
                if ((config_dir = wstrdup(value)) == NULL) {
                    ret = -3;
                    goto free_substring;
                }
            }
        }
        else if (strcasecmp(keyword, "logdir") == 0) {
            char *logdir = NULL;
            Output *outputs_scan = outputs;
            Output *previous_scan = NULL;
            Output *new_output;

            while (outputs_scan != NULL) {
                if (outputs_scan->directory != NULL &&
                    strcmp(outputs_scan->directory, value) == 0) {
                    (*cur_block)->output = outputs_scan;
                    goto duplicate_output;
                }
                previous_scan = outputs_scan;
                outputs_scan = outputs_scan->next_output;
            }
            if ((new_output = wmalloc(sizeof *new_output)) == NULL ||
                (logdir = wstrdup(value)) == NULL) {
                free(new_output);
                free(logdir);
                ret = -3;
                goto free_substring;
            }
            if (strcasecmp(value, "NONE") != 0) {
                new_output->directory = logdir;
            }
            else {
                free(logdir);
                new_output->directory = NULL;
            }
            new_output->dir_fd = -1;
            new_output->fp = NULL;
            new_output->perms = (*cur_block)->perms;
            new_output->size = (off_t) 0;
            new_output->maxsize = (*cur_block)->maxsize;
            new_output->maxfiles = (*cur_block)->maxfiles;
            new_output->maxtime = (*cur_block)->maxtime;
            new_output->postrotate_cmd = (*cur_block)->postrotate_cmd;
            new_output->showrepeats = (*cur_block)->showrepeats;
            new_output->stamp_fmt = (*cur_block)->stamp_fmt;
            new_output->flush = (*cur_block)->flush;
            new_output->compress = (*cur_block)->compress;
            new_output->compress_delay = (*cur_block)->compress_delay;
            new_output->dt.previous_prg = NULL;
            new_output->dt.previous_info = NULL;
            new_output->dt.sizeof_previous_prg = (size_t) 0U;
            new_output->dt.sizeof_previous_info = (size_t) 0U;
            new_output->dt.previous_sizeof_prg = (size_t) 0U;
            new_output->dt.previous_sizeof_info = (size_t) 0U;
            new_output->dt.same_counter = 0U;
            new_output->rate.usec_between_msgs = (*cur_block)->usec_between_msgs;
            new_output->rate.bucket_size = (*cur_block)->burst_length;
            new_output->rate.token_bucket = (*cur_block)->burst_length;
            new_output->rate.last_tick = 0;
            new_output->next_output = NULL;
            if (previous_scan != NULL) {
                previous_scan->next_output = new_output;
            }
            else {
                outputs = new_output;
            }
            (*cur_block)->output = new_output;
            duplicate_output:
            (void) 0;
        }
        else if (strcasecmp(keyword, "command") == 0) {
            char *command = NULL;
            struct stat st;
            char *p = NULL;

            if ((command = wstrdup(value)) == NULL) {
                ret = -3;
                goto free_substring;
            }

            p = strchr(command, (int) ' ');
            if (p != NULL) {
                *p = '\0';
            }
            if (stat(command, &st) < 0) {
                warnp("Ignoring command \"%s\"", command);
                free(command);
                ret = 0;
                goto free_substring;
            }
            free(command);

            if (((*cur_block)->command = wstrdup(value)) == NULL) {
                ret = -3;
                goto free_substring;
            }
        }
        else if (strcasecmp(keyword, "program") == 0) {
            if (((*cur_block)->program = wstrdup(value)) == NULL) {
                ret = -3;
                goto free_substring;
            }
        }
        else if (strcasecmp(keyword, "postrotate_cmd") == 0) {
            if (((*cur_block)->postrotate_cmd = wstrdup(value)) == NULL) {
                ret = -3;
                goto free_substring;
            }
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->postrotate_cmd = (*cur_block)->postrotate_cmd;
            }
        }
        else if (strncmp(keyword, "remote_host", strlen("remote_host")) == 0) {

            char *name = extract_remote_host_name(keyword, "remote_host");
            RemoteHost *current_remote_host = find_or_add_remote_host(name, value, DEFAULT_UPD_PORT, LEGACY, LOG_DEBUG);
            free(name);

            if (current_remote_host != NULL) {
                if (update_remote_host_field(&current_remote_host->hostname, value) != 0) {
                    ret = -3;
                    goto free_substring;
                }
            }
        }
        else if (strncmp(keyword, "remote_port", strlen("remote_port")) == 0) {

            char *name = extract_remote_host_name(keyword, "remote_port");
            RemoteHost *current_remote_host = find_remote_host(&remote_hosts, name);
            free(name);

            if (current_remote_host != NULL) {
                if (update_remote_host_field(&current_remote_host->port, value) != 0) {
                    ret = -3;
                    goto free_substring;
                }
            }
        }
        else if (strncmp(keyword, "remote_format", strlen("remote_format")) == 0) {

            char *name = extract_remote_host_name(keyword, "remote_format");
            RemoteHost *current_remote_host = find_remote_host(&remote_hosts, name);
            free(name);

            if (current_remote_host != NULL) {
                current_remote_host->format = translate_log_format(value);
            }
        }
        else if (strncmp(keyword, "remote_severity_level", strlen("remote_severity_level")) == 0) {

            char *name = extract_remote_host_name(keyword, "remote_severity_level");
            RemoteHost *current_remote_host = find_remote_host(&remote_hosts, name);
            free(name);

            if (current_remote_host != NULL) {
                current_remote_host->severity_level = atoi(value);
            }
        }
        else if (strncmp(keyword, "remote_log", strlen("remote_log")) == 0) {
            int value_int = atoi(value);
            char *name = extract_remote_host_name(keyword, "remote_log");
            RemoteHost *current_remote_host = find_remote_host(&remote_hosts, name);
            free(name);

            if (current_remote_host != NULL) {
                if (value_int == 1) {
                    RemoteHost **temp = wrealloc((*cur_block)->hosts, ((*cur_block)->num_hosts + 1) * sizeof(RemoteHost *));
                    if (temp == NULL) {
                        warn("failed to realloc memory for remote hosts");
                        free((*cur_block)->hosts);
                        (*cur_block)->hosts = NULL;
                        ret = -3;
                        goto free_substring;
                    }
                    (*cur_block)->hosts = temp;
                    (*cur_block)->num_hosts++;
                    (*cur_block)->hosts[(*cur_block)->num_hosts - 1] = current_remote_host;
                }
                else if (value_int == 0) {
                    /* remove the RemoteHost from the ConfigBlock if already added in default values */
                    int found = 0;
                    for (int i = 0; i < (*cur_block)->num_hosts; i++) {
                        if ((*cur_block)->hosts[i] == current_remote_host) {
                            found = 1;
                            for (int j = i; j < (*cur_block)->num_hosts - 1; j++) {
                                (*cur_block)->hosts[j] = (*cur_block)->hosts[j + 1];
                            }
                            (*cur_block)->num_hosts--;
                            break;
                        }
                    }
                    if (found) {
                        RemoteHost **temp = wrealloc((*cur_block)->hosts, (*cur_block)->num_hosts * sizeof(RemoteHost *));
                        if (temp == NULL && (*cur_block)->num_hosts > 0) {
                            warn("failed to realloc memory for remote hosts");
                            free((*cur_block)->hosts);
                            (*cur_block)->hosts = NULL;
                            ret = -3;
                            goto free_substring;
                        }
                        (*cur_block)->hosts = temp;
                    }
                }
            }
        }
        else if (strcasecmp(keyword, "break") == 0) {
            (*cur_block)->brk = atoi(value);
        }
        else if (strcasecmp(keyword, "stamp_fmt") == 0) {
            if (((*cur_block)->stamp_fmt = wstrdup(value)) == NULL) {
                ret = -3;
                goto free_substring;
            }
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->stamp_fmt = (*cur_block)->stamp_fmt;
            }
        }
        else if (strcasecmp(keyword, "flush") == 0) {
            if (atoi(value)) {
                (*cur_block)->flush = FLUSH_ALWAYS;
            }
            else {
                (*cur_block)->flush = FLUSH_NEVER;
            }
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->flush = (*cur_block)->flush;
            }
        }
        else if (strcasecmp(keyword, "ratelimit") == 0) {
            double base_rate;
            int64_t usec_between_msgs;
            char *end;

            base_rate = strtod(value, &end);
            if (end == value) {
                warnp("Missing number : [%s]", value);
                ret = -6;
                goto free_substring;
            }
            if (base_rate < 0.) {
                warn("Negative number : [%s]", value);
                ret = -6;
                goto free_substring;
            }

            if (base_rate) {
                double usec;
                if (end[0] != '/') {
                    warn("Missing unit of time : [%s]", value);
                    ret = -6;
                    goto free_substring;
                }
                switch (end[1]) {
                case 's': usec = 1000000.; break;
                case 'm': usec = 1000000. * 60; break;
                case 'h': usec = 1000000. * 60 * 60; break;
                case 'd': usec = 1000000. * 60 * 60 * 24; break;
                default:
                    warn("Invalid unit of time : [%s]", end + 1);
                    ret = -6;
                    goto free_substring;
                }
                usec_between_msgs = usec / base_rate;
            }
            else {
                usec_between_msgs = base_rate;
            }

            assert(usec_between_msgs >= 0);
            (*cur_block)->usec_between_msgs = usec_between_msgs;
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->rate.usec_between_msgs =
                    usec_between_msgs;
                }
        }
        else if (strcasecmp(keyword, "ratelimit_burst") == 0) {
            int burst_length = atoi(value);
            if (burst_length < 1) {
                warn("Non-positive bust length : [%s]", value);
                ret = -6;
                goto free_substring;
            }
            (*cur_block)->burst_length = burst_length;
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->rate.bucket_size = burst_length;
                (*cur_block)->output->rate.token_bucket = burst_length;
            }
        }
        else if (strcasecmp(keyword, "log_format") == 0) {
            (*cur_block)->log_format = translate_log_format(value);
        }
        else if (strcasecmp(keyword, "log_severity") == 0) {
            if (atoi(value)) {
                (*cur_block)->log_severity = true;
            }
            else {
                (*cur_block)->log_severity = false;
            }
        }
        else if (strcasecmp(keyword, "socket") == 0) {
            (*cur_block)->source = add_data_source(LOGLINETYPE_SYSLOG, value, false);
        }
        else if (strcasecmp(keyword, "compress") == 0) {
            (*cur_block)->compress = atoi(value) == 1 ? true : false;
#ifndef WITH_COMPRESS
            if ((*cur_block)->compress) {
                warn("Log compression configuration ignored as support not compiled in");
            }
#endif
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->compress = (*cur_block)->compress;
            }
        }
        else if (strcasecmp(keyword, "compress_delay") == 0) {
            (*cur_block)->compress_delay = atoi(value);
            if ((*cur_block)->output != NULL) {
                (*cur_block)->output->compress_delay = (*cur_block)->compress_delay;
            }
        }
        else {
            err("Unknown keyword '%s'! line: %s", keyword, line);
        }
free_substring:
        pcre2_substring_free((PCRE2_UCHAR *)keyword);
        pcre2_substring_free((PCRE2_UCHAR *)value);
    }
free_match_data:
    pcre2_match_data_free(match_data);
    return ret;
}

/* config file names must end with ".conf" */
static int conffile_filter(const struct dirent *ep)
{
    return pcre2_match(re_conffile, (PCRE2_SPTR)ep->d_name, PCRE2_ZERO_TERMINATED,
                       0, 0, pcre_matches, NULL) >= 0;
}

static int configParser(const char * const file)
{
    char line[LINE_MAX];
    FILE *fp = NULL;
    pcre2_code *re_newblock;
    pcre2_code *re_newstmt;
    pcre2_code *re_comment;
    pcre2_code *re_null;
    int retcode = 0;
    ConfigBlock default_block = {
            DEFAULT_MINIMUM,           /* minimum */
            DEFAULT_MAXIMUM,           /* maximum */
            NULL,                      /* facilities */
            0,                         /* nb_facilities */
            NULL,                      /* regexes */
            0,                         /* nb_regexes */
            (off_t) DEFAULT_MAXSIZE,   /* maxsize */
            DEFAULT_MAXFILES,          /* maxfiles */
            (time_t) DEFAULT_MAXTIME,  /* maxtime */
            (mode_t) DEFAULT_PERMS,    /* perms */
            NULL,                      /* output */
            NULL,                      /* command */
            NULL,                      /* program */
            0,                         /* break flag */
            NULL,                      /* program_regexes */
            0,                         /* program_nb_regexes */
            NULL,                      /* next_block */
            NULL,                      /* postrotate_cmd */
            0,                         /* showrepeats */
            DEFAULT_STAMP_FMT,         /* stamp_fmt */
            FLUSH_DEFAULT,             /* flush */
            0,                         /* usec_between_msgs */
            1,                         /* max_burst_length */
            NULL,                      /* list of remote hosts */
            0,                         /* number of remote hosts */
            DEFAULT_LOG_FORMAT,        /* log format */
            false,                     /* severity level in legacy formats */
            NULL,                      /* data source */
            false,                     /* compress */
            DEFAULT_COMPRESS_DELAY,    /* compress delay */
    };
    ConfigBlock *cur_block = &default_block;

    if ((fp = fopen(file, "re")) == NULL) {
        warnp("Can't open the configuration file");
        return -2;
    }
    re_newblock = wpcre2_compile(":\\s*$", 0);
    re_newstmt = wpcre2_compile("^\\s*(.+?)\\s*=\\s*\"?([^\"]*)\"?\\s*$", 0);
    re_comment = wpcre2_compile("^\\s*#", 0);
    re_null = wpcre2_compile("^\\s*$", 0);
    if (!re_newblock || !re_newstmt || !re_comment || !re_null) {
        retcode = -1;
        goto rtn;
    }
    while (fgets(line, sizeof line, fp) != NULL) {
        if ((retcode = parseLine(line, &cur_block, &default_block,
                                 re_newblock, re_newstmt,
                                 re_comment, re_null)) != 0) {
            break;
        }
    }

    /* read all config files of an eventually configured directory */
    if (retcode == 0 && config_dir != NULL) {
        struct dirent **dp;
        int count;
        int i;

        count = scandir(config_dir, &dp, conffile_filter, alphasort);
        if (count == -1) {
            warnp("Can't scan the config dir %s", config_dir);
            retcode = -1;
            goto rtn;
        }

        for (i = 0; i < count; i++) {
            struct dirent *ep = dp[i];
            FILE *fp2 = NULL;
            char *file_path = NULL;

            if ((file_path = wmalloc(strlen(ep->d_name) + strlen(config_dir) + 2)) == NULL) {
                retcode = -1;
                goto rtn;
            }
            sprintf(file_path, "%s/%s", config_dir, ep->d_name);
            if ((fp2 = fopen(file_path, "re")) == NULL) {
                warnp("Can't open the config file %s", file_path);
                retcode = -1;
                free(file_path);
                goto rtn;
            }

            while (fgets(line, sizeof line, fp2) != NULL) {
                if ((retcode = parseLine(line, &cur_block, &default_block,
                                         re_newblock, re_newstmt,
                                         re_comment, re_null)) != 0) {
                    break;
                }
            }

            free(file_path);
            fclose(fp2);
        }
        free(dp);
    }

 rtn:
    if (re_newblock != NULL) {
        pcre2_code_free(re_newblock);
    }
    if (re_newstmt != NULL) {
        pcre2_code_free(re_newstmt);
    }
    if (re_comment != NULL) {
        pcre2_code_free(re_comment);
    }
    if (re_null != NULL) {
        pcre2_code_free(re_null);
    }
    fclose(fp);

    return retcode;
}

static void clearargs(int argc, char **argv)
{
#ifndef NO_PROCNAME_CHANGE
# if defined(__linux__) && !defined(HAVE_SETPROCTITLE)
    int i;

    for (i = 0; environ[i] != NULL; i++);
    argv0 = argv;
    if (i > 0) {
        argv_lth = environ[i-1] + strlen(environ[i-1]) - argv0[0];
    }
    else {
        argv_lth = argv0[argc-1] + strlen(argv0[argc-1]) - argv0[0];
    }
    if (environ != NULL) {
        char **new_environ;
        unsigned int env_nb = 0U;

        while (environ[env_nb] != NULL) {
            env_nb++;
        }
        if ((new_environ = malloc((1U + env_nb) * sizeof (char *))) == NULL) {
            abort();
        }
        new_environ[env_nb] = NULL;
        while (env_nb > 0U) {
            env_nb--;
            /* Can any bad thing happen if strdup() ever fails? */
            new_environ[env_nb] = xstrdup(environ[env_nb]);
        }
        environ = new_environ;
    }
# else
    (void) argc;
    (void) argv;
# endif
#endif
}

#ifndef HAVE_SETPROGNAME
static void setprogname(const char * const title)
{
#ifndef NO_PROCNAME_CHANGE
# ifdef HAVE_SETPROCTITLE
    setproctitle("-%s", title);
# elif defined(__linux__)

    if (argv0 != NULL) {
        memset(argv0[0], 0, argv_lth);
        strncpy(argv0[0], title, argv_lth - 2);
        argv0[1] = NULL;
    }
# elif defined(__hpux__)
    union pstun pst;

    pst.pst_command = title;
    pstat(PSTAT_SETCMD, pst, strlen(title), 0, 0);
# endif
#endif
    (void) title;
}
#endif

static int writeAll(int fd, const char *line, size_t s)
{
    size_t out = 0;
    while (out < s) {
        int w = write(fd, &line[out], s - out);
        if (w == -1 && errno != EINTR) {
            return -1;
        } else if (w > 0) {
            out += w;
        }
    }
    return 0;
}

static int readAll0(int fd, char *line, size_t s)
{
    size_t in = 0;
    int r;
    do {
        r = read(fd, &line[in], s - in);
        if (r == -1 && errno != EINTR) {
            return -1;
        } else if (r > 0) {
            in += r;
        }
    } while (in < s && r != 0);
    if (in < s) {
        line[in] = '\0';
        return 0;
    }
    return -1;
}

static int getKernelDataSource(DataSource *source)
{
#ifdef HAVE_KLOGCTL
    int fdpipe[2];
    pid_t pgid;
    int loop = 1;
#endif

#ifdef HAVE_KLOGCTL
    /* larger buffers compared to a pipe() */
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fdpipe) < 0) {
        warnp("Unable to create a pipe");
        close(source->fd);
        return -3;
    }
    pgid = getpgrp();
    if ((child = fork()) < (pid_t) 0) {
        warnp("Unable to create the klogd child");
        close(source->fd);
        return -3;
    }
    else if (child == (pid_t) 0) {
        char line[LINE_MAX];
        int s;

        /* Close non-kernel sources */
        for (DataSource *ds = data_sources; ds; ds = ds->next_source) {
            if (ds->fd != -1) {
                close(ds->fd);
                ds->fd = -1;
            }
        }

        close(fdpipe[0]);
        signal(SIGUSR1, SIG_IGN);
        signal(SIGUSR2, SIG_IGN);
        setpgid((pid_t) 0, pgid);
        setprogname(PROGNAME_KERNEL);
        if (klogctl(1, NULL, 0) < 0 ||
            klogctl(8, NULL, console_level) < 0 ||
            klogctl(6, NULL, 0) < 0) {
            warnp("Unable to control the kernel logging device");
            return -4;
        }

        while (loop) {
            while ((s = klogctl(2, line, sizeof (line))) < 0 && errno == EINTR) {
                continue;
            }
            /* make sure we write the whole buffer into the pipe
               line parsing is done on the other end */
            if (s == -1 || writeAll(fdpipe[1], line, s)) {
                loop = 0;
                break;
            }
        }
        klogctl(7, NULL, 0);
        klogctl(0, NULL, 0);

        return 0;
    }
    close(fdpipe[1]);
    source->fd = fdpipe[0];
#else                                  /* !HAVE_KLOGCTL */
    {
        int klogfd;

        if ((klogfd = open(KLOG_FILE, O_RDONLY)) < 0) {
            return source->required ? -1 : 0; /* non-fatal? */
        }
        source->fd = klogfd;
    }
#endif
    source->semantics = SOCK_STREAM;

    return 0;
}

static int getSyslogDataSource(DataSource *source)
{
    struct sockaddr_un sa;
    int fd;

    source->semantics = SOCK_DGRAM;
    if ((fd = socket(PF_UNIX, source->semantics | SOCK_CLOEXEC, 0)) < 0) {
        warnp("Unable to create a local socket");
        return -1;
    }
    sa.sun_family = AF_UNIX;
    if (snprintf(sa.sun_path, sizeof sa.sun_path, "%s", source->path) < 0) {
        warnp("Socket name too long");
        close(fd);
        return -2;
    }
    unlink(sa.sun_path);
    if (bind(fd, (struct sockaddr *) &sa, (socklen_t) sizeof sa) < 0) {
        warnp("Unable to bind local socket: %s", source->path);
        close(fd);
        /* The earlier failures are fatal; binding failure could mean that
         * the parent directory is missing and this source is not applicable. */
        return source->required ? -1 : 0;
    }
    chmod(sa.sun_path, 0666);
    source->fd = fd;
    return 0;
}

static int getDataSources(void)
{
    DataSource *source;
    int ret = 0;
    int count = 0;

    /* setup the signal handler pipe */
    if (socketpair(AF_LOCAL, SOCK_STREAM | SOCK_CLOEXEC, 0, dolog_queue) < 0) {
        if (pipe2(dolog_queue, O_CLOEXEC) < 0) {
            warnp("Unable to create a pipe");
            return -4;
        }
    }

    for (source = data_sources; ret == 0 && source; source = source->next_source) {
        if (source->type == LOGLINETYPE_KLOG) {
            ret = getKernelDataSource(source);
        } else {
            ret = getSyslogDataSource(source);
        }
        count += (source->fd == -1) ? 0 : 1;
    }
    assert(ret <= 0);
    return ret == 0 ? count : ret;
}

static int spawnCommand(const char * const command, const char * const date,
                        const char * const prg, const char * const info,
                        int dir)
{
    pid_t pid;

    if (spawn_recursion) {
        return 1;
    }
    spawn_recursion++;

    pid = fork();
    if (pid == 0) {
        if (dir != -1) {
            fchdir(dir);
            close(dir);
        }
        execl(command, command, date, prg, info, (char *) NULL);
        _exit(127);
    }

    if (verbose)
        doLog("Forked command \"%s \"%s\" \"%s\" \"%s\" [%u].",
              command, date, prg, info, (unsigned) pid);
    spawn_recursion--;
    return 0;
}

static int parseLogLine(const LogLineType loglinetype, char *line,
                        int * const logcode,
                        const char ** const prg,
                        const char ** const pid, char ** const info)
{
#ifndef HAVE_KLOGCTL
    if (loglinetype != LOGLINETYPE_KLOG) {
#endif
        if (*line != '<') {
            return -1;
        }
        line++;
        if ((*logcode = atoi(line)) <= 0) {
            return -1;
        }
        while (*line != '>') {
            if (*line == 0) {
                return -1;
            }
            line++;
        }
        line++;
#ifndef HAVE_KLOGCTL
    }
    else {
        *logcode = 0;
    }
#endif

    if (loglinetype == LOGLINETYPE_KLOG) {
        *logcode |= LOG_KERN;
        *prg = CF_PROGNAME_KERNEL;
        *pid = "0";
        *info = line;
        return 0;
    }
    while (*line != ':') {
        if (*line == 0) {
            return -1;
        }
        line++;
    }
    line++;
    while (isspace(*line) == 0) {
        if (*line == 0) {
            return -1;
        }
        line++;
    }
    *line++ = 0;
    *prg = line;
    while (*line != '[' && *line != ':') {
        if (*line == 0) {
            return -1;
        }
        line++;
    }
    if (*line == '[') {
        *line++ = 0;
        *pid = line;
        while (*line != ']') {
            if (*line == 0) {
                return -1;
            }
            line++;
        }
        *line++ = 0;
        while (*line != ':') {
            if (*line == 0) {
                return -1;
            }
            line++;
        }
    }
    else {
        *line = 0;
    }
    line++;
    while (isspace(*line) != 0) {
        if (*line == 0) {
            return -1;
        }
        line++;
    }
    *info = line;

    return 0;
}

static bool is_compressed(const char *name)
{
    return pcre2_match(re_compressed, (PCRE2_SPTR)name, PCRE2_ZERO_TERMINATED,
                       0, 0, pcre_matches, NULL) >= 0;
}

/* Identify details of rotated log. Returns true on success,
 * false if the filename is not in a conformant pattern */
static bool oldlog_identify(struct tm *stamp, const struct dirent *dirent)
{
    char *s = strptime(dirent->d_name,
                       OUTPUT_DIR_LOGFILES_PREFIX OUTPUT_DIR_LOGFILES_SUFFIX,
                       stamp);
    return s && (*s == '\0' || is_compressed(s));
}

int oldlog_filter(const struct dirent *a)
{
    struct tm ta;

    return oldlog_identify(&ta, a);
}

int oldlog_sorter(const struct dirent **a, const struct dirent **b)
{
    struct tm ta, tb;

    oldlog_identify(&ta, *a);
    oldlog_identify(&tb, *b);

    return timegm(&ta) - timegm(&tb);
}

#ifndef WITH_COMPRESS
static void compressLogFile(int, const char *)
{
}
#else
static void compressLogFile(int dir_fd, const char *in_name)
{
    int in_fd, out_fd;
    struct stat statbuf;
    char *in_buf;
    char *out_name;
    int sz = 0;
    gzFile gz;

    if ((in_fd = openat(dir_fd, in_name, O_RDONLY)) == -1) {
        return;
    }
    if (fstat(in_fd, &statbuf) == -1 ||
        (in_buf = mmap(NULL, statbuf.st_size, PROT_READ, MAP_SHARED, in_fd, 0)) == MAP_FAILED) {
        goto fail1;
    }

    sz = asprintf(&out_name, "%s.gz", in_name);
    if (sz == -1) {
        goto fail2;
    }

    out_fd = openat(dir_fd, out_name, O_CREAT | O_RDWR | O_TRUNC, statbuf.st_mode);
    free(out_name);
    if (out_fd == -1) {
        goto fail2;
    }

    if ((gz = gzdopen(out_fd, "w")) == NULL) {
        close(out_fd);
        goto fail2;
    }

    sz = gzwrite(gz, in_buf, statbuf.st_size);
    if (gzclose(gz) == Z_OK && sz > 0) {
        unlinkat(dir_fd, in_name, 0);
    } else {
        sz = 0;
    }

fail2:
    munmap(in_buf, statbuf.st_size);
fail1:
    close(in_fd);
    if (sz <= 0) {
        warn("Unable to compress [%s]", in_name);
    }
}
#endif

static int rotateLogFiles(const char * const directory, int dirfd,
                          const int maxfiles, bool compress, int compress_delay)
{
    struct dirent **dirent;
    int foundlogs;
    int ret = 0;
    int i;

#ifdef HAVE_SCANDIRAT
    (void) directory;
    foundlogs = scandirat(dirfd, ".", &dirent, oldlog_filter, oldlog_sorter);
#else
    foundlogs = scandir(directory, &dirent, oldlog_filter, oldlog_sorter);
#endif
    for (i = 0; i < foundlogs; i++) {
        if (i < foundlogs - maxfiles) {
            /* Delete excess logs */
            if (unlinkat(dirfd, dirent[i]->d_name, 0) < 0) {
                ret = -2;
            }
        } else if (compress &&
                   i < foundlogs - compress_delay &&
                   !is_compressed(dirent[i]->d_name)) {
            /* Compress old logs; ignore failures */
            compressLogFile(dirfd, dirent[i]->d_name);
        }
    }
    free(dirent);

    return ret;
}

static int rateLimit(RateLimiter * const rl)
{
    struct timeval tv;
    int64_t current_tick, diff_ticks;

    if (rl->usec_between_msgs == 0) {
        return 0; /* output channel is not limited */
    }
    if (gettimeofday(&tv, NULL)) {
        return 0; /* if in doubt, never limit */
    }

    /* Fill up bucket with one token every usec_between_msgs microseconds */
    current_tick = tv.tv_sec * (int64_t)1000000 + tv.tv_usec;
    current_tick /= rl->usec_between_msgs;
    diff_ticks = current_tick - rl->last_tick;
    if (diff_ticks > 0) {
        diff_ticks += rl->token_bucket;
        if (diff_ticks < rl->bucket_size) {
            rl->token_bucket = (int)diff_ticks;
        }
        else { /* bucket overflow */
            rl->token_bucket = rl->bucket_size;
        }
    }
    rl->last_tick = current_tick;

    /* Log message only if token available to pay for it */
    if (rl->token_bucket <= 0) {
        return 1; /* suppress this message due to rate limit */
    }
    --rl->token_bucket;

    return 0; /* message is within limit */
}

static int readWriteTimestamp(Output *output)
{
    char ts_str[22]; /* Long enough for uint64_t + "\n\0" */
    int fd = -1;
    int ret;

    if ((fd = openat(output->dir_fd, OUTPUT_DIR_TIMESTAMP, O_RDONLY)) == -1) {
recreate_ts:
        output->creatime = time(NULL);
        if ((fd = openat(output->dir_fd, OUTPUT_DIR_TIMESTAMP,
                         O_CREAT | O_TRUNC | O_WRONLY, 0666)) == -1 ||
            ((size_t) snprintf(ts_str, sizeof ts_str, "%llu\n",
                               (unsigned long long) output->creatime)) >= sizeof ts_str ||
            writeAll(fd, ts_str, strlen(ts_str))) {

            warnp("Unable to write the timestamp [%s/%s]", output->directory, OUTPUT_DIR_TIMESTAMP);
            ret = -3;
            goto finish;
        }
    }
    else {
        unsigned long long creatime_;

        if (readAll0(fd, ts_str, sizeof ts_str) ||
            sscanf(ts_str, "%llu", &creatime_) <= 0) {
            /* Could not read timestamp from opened file so recreate it */
            close(fd);
            goto recreate_ts;
        }
        output->creatime = (time_t) creatime_;
    }
    ret = 0;
finish:
    if (fd != -1) {
        close(fd);
    }
    return ret;
}

static int writeLogLine(Output * const output, const char * const date,
                        const char * const prg, const char * const pid, const char * const info, const int priority,
                        const int facility, LogFormat log_format, const bool log_severity)
{
    size_t sizeof_prg;
    size_t sizeof_info;
    time_t now;

    if (output == NULL || output->directory == NULL ||
        (sizeof_prg = strlen(prg)) <= (size_t) 0U ||
        (sizeof_info = strlen(info)) <= (size_t) 0U) {
        return 0;
    }
    if (sizeof_info > MAX_SIGNIFICANT_LENGTH) {
        sizeof_info = MAX_SIGNIFICANT_LENGTH;
    }
    if (sizeof_prg > MAX_SIGNIFICANT_LENGTH) {
        sizeof_prg = MAX_SIGNIFICANT_LENGTH;
    }

    if (rateLimit(&output->rate)) {
        return 0;
    }
    if (output->showrepeats == 0 &&
        sizeof_info == output->dt.previous_sizeof_info &&
        sizeof_prg == output->dt.previous_sizeof_prg &&
        memcmp(output->dt.previous_info, info, sizeof_info) == 0 &&
        memcmp(output->dt.previous_prg, prg, sizeof_prg) == 0) {
        if (output->dt.same_counter < UINT_MAX) {
            output->dt.same_counter++;
        }
        return 0;
    }

    if (sizeof_info > output->dt.sizeof_previous_info) {
        char *pp = output->dt.previous_info;

        if ((pp = wrealloc(output->dt.previous_info, sizeof_info)) != NULL) {
            output->dt.previous_info = pp;
            memcpy(output->dt.previous_info, info, sizeof_info);
            output->dt.sizeof_previous_info = sizeof_info;
        }
    }
    else {
        memcpy(output->dt.previous_info, info, sizeof_info);
        output->dt.previous_sizeof_info = sizeof_info;
    }
    if (sizeof_prg > output->dt.sizeof_previous_prg) {
        char *pp = output->dt.previous_prg;

        if ((pp = wrealloc(output->dt.previous_prg, sizeof_prg)) != NULL) {
            output->dt.previous_prg = pp;
            memcpy(output->dt.previous_prg, prg, sizeof_prg);
            output->dt.sizeof_previous_prg = sizeof_prg;
        }
    }
    else {
        memcpy(output->dt.previous_prg, prg, sizeof_prg);
        output->dt.previous_sizeof_prg = sizeof_prg;
    }
    now = time(NULL);
    if (output->fp == NULL) {
        int fd;
        FILE *fp;

    testdir:
        if (output->dir_fd == -1
            && (output->dir_fd = open(output->directory, O_RDONLY |
                                      O_DIRECTORY | O_CLOEXEC)) == -1) {
            if (errno == ENOTDIR &&
                unlink(output->directory) < 0) {
                warnp("Can't unlink [%s]", output->directory);
                return -1;
            }
            if (mkdir(output->directory, output->perms) < 0) {
                warnp("Can't create [%s]", output->directory);
                return -1;
            }
            goto testdir;
        }
        if ((fd = openat(output->dir_fd, OUTPUT_DIR_CURRENT, O_WRONLY |
                         O_CREAT | O_APPEND | O_CLOEXEC, 0666)) == -1) {
            goto no_file;
        }
        if ((fp = fdopen(fd, "a")) == NULL) {
            close(fd);
            goto no_file;
        }
        if (readWriteTimestamp(output) < 0) {
            fclose(fp);
            goto no_file;
        }
        if (output->maxtime) {
            output->creatime -= (output->creatime % output->maxtime);
        }
        output->size = (off_t) ftell(fp);
        output->fp = fp;
    }
    if ((output->maxsize != 0) && (output->maxtime != 0)) {
        if (output->size >= output->maxsize ||
            now > (output->creatime + output->maxtime)) {
            struct tm *time_gm;
            char filename[1 + sizeof OUTPUT_DIR_LOGFILES_PREFIX
                          OUTPUT_DIR_LOGFILES_LONGEST_SUFFIX] = OUTPUT_DIR_LOGFILES_PREFIX;

            if (output->fp == NULL) {
                warnf("Internal inconsistency");
                return -6;
            }
            if ((time_gm = gmtime(&now)) == NULL) {
                warnp("Unable to find the current date");
                return -4;
            }
            if (strftime(filename + strlen(filename), sizeof filename - strlen(filename),
                        OUTPUT_DIR_LOGFILES_SUFFIX, time_gm) == 0)
            {
                warnp("Path name too long for new path in [%s]", output->directory);
                return -2;
            }
            fclose(output->fp);
            output->fp = NULL;
            if (renameat(output->dir_fd, OUTPUT_DIR_CURRENT,
                         output->dir_fd, filename) < 0 &&
                unlinkat(output->dir_fd, OUTPUT_DIR_CURRENT, 0) < 0) {
                warnp("Unable to rename [%s] to [%s] in %s", OUTPUT_DIR_CURRENT, filename, output->directory);
                close(output->dir_fd);
                output->dir_fd = -1;
                return -5;
            }
            if (output->postrotate_cmd != NULL) {
                char *abs_path;
                if (asprintf(&abs_path, "%s/%s", output->directory, filename) < 0 ) {
                    warnp("Allocation failure preparing postrotate command");
                    return -2;
                }
                spawnCommand(output->postrotate_cmd, date, prg, abs_path, -1);
                free(abs_path);
            }
            rotateLogFiles(output->directory, output->dir_fd, output->maxfiles,
                           output->compress, output->compress_delay);
            unlinkat(output->dir_fd, OUTPUT_DIR_TIMESTAMP, 0);

            /* This is a reasonable time to force a re-resolve of log directory */
            close(output->dir_fd);
            output->dir_fd = -1;

            goto testdir;
        }
    }
    if (output->dt.same_counter > 0U) {
        if (output->dt.same_counter == 1) {
            fprintf(output->fp, LAST_OUTPUT_TWICE);
            output->size += (off_t) (sizeof LAST_OUTPUT_TWICE - (size_t) 1U);
        }
        else {
            int fps;

            fps = fprintf(output->fp, LAST_OUTPUT, output->dt.same_counter);
            if (fps >= (int) (sizeof LAST_OUTPUT - sizeof "%u")) {
                output->size += (off_t) fps;
            }
            else if (fps > 0) {
                output->size += (off_t) (sizeof LAST_OUTPUT + (size_t) 10U);
            }
        }
        output->dt.same_counter = 0U;
    }
    char *line = build_log_line(prg, pid, info, log_format, date, priority, facility, false, log_severity);
    fprintf(output->fp, "%s", line);
    output->size += (off_t) strlen(line);
    output->size += (off_t) 5;
    if (output->flush == FLUSH_ALWAYS ||
        (output->flush == FLUSH_DEFAULT && synchronous != (sig_atomic_t) 0)) {
        fflush(output->fp);
    }
    free(line);
    return 0;

no_file:
    if (output->dir_fd != -1) {
        close(output->dir_fd);
        output->dir_fd = -1;
    }
    warnp("Unable to access [%s/%s]", output->directory, OUTPUT_DIR_CURRENT);
    return -3;
}

/* send a line to a remote syslog server */
static int sendRemote(const char * const prg, const char * const pid,
                      const char * const info, RemoteHost *host, const char * const datebuf,
                      const int priority, const int facility, bool log_severity)
{
    struct timespec now;
    struct addrinfo hints;
    struct addrinfo *rp;
    char *line = NULL;
    int ret = 0;

    /* prepare log entry */
    line = build_log_line(prg, pid, info, host->format, datebuf, priority, facility, true, log_severity);

    if (line == NULL) {
        return -1;
    }

    /* everything seems to be ready to send to remote host immediatelly */
    clock_gettime(CLOCK_MONOTONIC, &now);
    if ((host->sock >= 0) &&
        ((host->last_dns.tv_sec + DEFAULT_DNS_LOOKUP_INTERVERVAL) > now.tv_sec)) {
        if (sendto(host->sock, line, strlen(line), 0, host->result->ai_addr, host->result->ai_addrlen) == -1) {
            close(host->sock);
            host->sock = -1;
        }
        else {
            free(line);
            return 0;
        }
    }

    /* sending failed or DNS info is too old, try again after updated DNS */
    clock_gettime(CLOCK_MONOTONIC, &host->last_dns);
    memset(&hints, 0, sizeof(struct addrinfo));
    hints.ai_family = AF_UNSPEC;
    hints.ai_flags = AI_ADDRCONFIG | AI_CANONNAME;
    hints.ai_socktype = SOCK_DGRAM;
    if (host->result != NULL) {
        freeaddrinfo(host->result);
        host->result = NULL;
    }
    if (getaddrinfo(host->hostname, host->port, &hints, &host->result) != 0) {
        free(line);
        return -1;
    }

    /* close an eventually open socket */
    if (host->sock >= 0) {
        close(host->sock);
        host->sock = -1;
    }

    /* establish the socket to the remote host using all its resolved addresses */
    for (rp = host->result; rp != NULL; rp = rp->ai_next) {
        if (host->sock < 0) {
            host->sock = socket(rp->ai_family,
                                rp->ai_socktype | SOCK_CLOEXEC,
                                rp->ai_protocol);
        }
        if (host->sock < 0) {
            continue;
        }

        if (connect(host->sock, rp->ai_addr, rp->ai_addrlen) == -1) {
            close(host->sock);
            host->sock = -1;
            continue;
        }

        /* try to send the line */
        if (sendto(host->sock, line, strlen(line), 0, rp->ai_addr, rp->ai_addrlen) == -1) {
            close(host->sock);
            host->sock = -1;
            continue;
        }
        else {
            break;
        }
    }
    free(line);

    if(!rp) {
        ret = -1;
    }

    return ret;
}

static void flushAll(void)
{
    ConfigBlock *block = config_blocks;
    while (block) {
        if (block->output && block->output->fp) {
            fflush_unlocked(block->output->fp);
        }
        block = block->next_block;
    }
}

static int get_stamp_fmt_timestamp(const char *stamp_fmt, char *datebuf, int datebuf_size)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm *tm = localtime(&ts.tv_sec);

    if ((!stamp_fmt) || (!datebuf) || datebuf_size < 1) {
        return -1;
    }

    if (tm) {
        /* make a copy as we may change the string */
        char *fmt_str = strdup(stamp_fmt);

        /* implement missing %:z of strtfmt */
        char *p = strstr(fmt_str, "%:z");
        if (p != NULL) {
            char *tmp = NULL;
            *p = '\0';
            if (asprintf(&tmp, "%s%+03d:%02d%s", fmt_str, (int) tm->tm_gmtoff / 3600, (int) (tm->tm_gmtoff % 3600) / 60, p + 3) <= 0) {
                return -1;
            }
            free(fmt_str);
            fmt_str = tmp;
        }

        /* Search for and process "%N" */
        p = fmt_str;
        while ((p = strchr(p, '%')) != NULL) {
            char *tmp = NULL;
            int n, m;
            unsigned scale;
            unsigned long precision;
            p++;
            if (*p == '%') {
                p++;
                continue;
            }
            n = strspn(p, "0123456789");
            if (p[n] != 'N') {
                p += n;
                continue;
            }
            /* We have "%[nnn]N" */
            p[-1] = '\0';
            p[n] = '\0';
            scale = 1;
            precision = 9;
            if (n) {
                int old_errno = errno;
                char *e = NULL;
                errno = 0;
                precision = strtoul(p, &e, 10);
                if (!errno && p != e && !*e) {
                    if (precision == 0 || precision > 9) {
                        precision = 9;
                    }
                    m = 9 - precision;
                    while (--m >= 0) {
                        scale *= 10;
                    }
                }
                errno = old_errno;
            }
            m = p - fmt_str;
            p += n + 1;
            if (asprintf(&tmp, "%s%0*u%s", fmt_str, (unsigned)precision, (unsigned)ts.tv_nsec / scale, p) <= 0) {
                break;
            }
            free(fmt_str);
            fmt_str = tmp;
            p = fmt_str + m;
        }
        strftime(datebuf, datebuf_size, fmt_str, tm);
        free(fmt_str);
    }

    return 0;
}

static int processLogLine(DataSource *source, const int logcode,
                          const char * const prg,
                          const char * const pid, char * const info)
{
    pcre2_match_data *match_data = pcre2_match_data_create(16, NULL);
    ConfigBlock *block = config_blocks;
    RegexWithSign *this_regex;
    const int facility = LOG_FAC(logcode);
    const int priority = LOG_PRI(logcode);
    int nb_regexes;
    int info_len;
    int prg_len;
    int regex_result;
    RemoteHost *cur_host = NULL;

    while (block != NULL) {
        if (block->facilities != NULL) {
            int nb = block->nb_facilities;
            const int * const facilities = block->facilities;

            while (nb > 0) {
                nb--;
                if (facility == facilities[nb]) {
                    goto facility_ok;
                }
            }
            goto nextblock;
        }
        facility_ok:
        if (priority > block->minimum && priority < block->maximum) {
            goto nextblock;
        }
        if (block->source != NULL && source != block->source) {
            goto nextblock;
        }
        if (block->program != NULL && strcasecmp(block->program, prg) != 0) {
            goto nextblock;
        }
        if ((nb_regexes = block->program_nb_regexes) > 0) {
            regex_result = 0;
            if ((prg_len = (int) strlen(prg)) < 0) {
                goto nextblock;
            }
            this_regex = block->program_regexeswithsign;
            do {
                if (this_regex->sign == REGEX_SIGN_POSITIVE) {
                    if (pcre2_match(this_regex->regex,
                                    (PCRE2_SPTR)prg, (PCRE2_SIZE)prg_len,
                                    0, 0, match_data, NULL) >= 0) {
                        /* pass, unless a program_neg_regex matches */
                        regex_result = 1;
                    }
                    else if (regex_result != 1) {
                        /* fail, unless another program_regex matches */
                        regex_result = -1;
                    }
                }
                else {
                    if (pcre2_match(this_regex->regex,
                                    (PCRE2_SPTR)prg, (PCRE2_SIZE)prg_len,
                                    0, 0, match_data, NULL) >= 0) {
                        /* fail immediately */
                        goto nextblock;
                    }
                    /* pass, unless a non-matching program_regex is found or another program_neg_regex matches */
                }
                this_regex++;
                nb_regexes--;
            } while (nb_regexes > 0);
            if (regex_result == -1) {
                goto nextblock;
            }
        }
        if ((info_len = (int) strlen(info)) <= 0) {
            goto nextblock;
        }
        if ((nb_regexes = block->nb_regexes) > 0 && *info != 0) {
            regex_result = 0;
            this_regex = block->regexeswithsign;
            do {
                if (this_regex->sign == REGEX_SIGN_POSITIVE) {
                    if (pcre2_match(this_regex->regex,
                                    (PCRE2_SPTR)info, (PCRE2_SIZE)info_len,
                                    0, 0, match_data, NULL) >= 0) {
                        /* pass, unless a neg_regex matches */
                        regex_result = 1;
                    }
                    else if (regex_result != 1) {
                        /* fail, unless another regex matches */
                        regex_result = -1;
                    }
                }
                else {
                    if (pcre2_match(this_regex->regex,
                                    (PCRE2_SPTR)info, (PCRE2_SIZE)info_len,
                                    0, 0, match_data, NULL) >= 0) {
                        /* fail immediately */
                        goto nextblock;
                    }
                    /* pass, unless a non-matching regex is found or another neg_regex matches */
                }
                this_regex++;
                nb_regexes--;
            } while (nb_regexes > 0);
            if (regex_result == -1) {
                goto nextblock;
            }
        }
        if ((size_t) info_len > MAX_LOG_LENGTH) {
            info[MAX_LOG_LENGTH] = 0;
        }

        char datebuf[100] = { '\0' };
        if (block->output && block->output->stamp_fmt[0]) {
            const char *timestamp_fmt = get_stamp_fmt_for_rfc_format(block->log_format);
            if (timestamp_fmt != NULL) {
                get_stamp_fmt_timestamp(timestamp_fmt, datebuf, sizeof(datebuf));
            }
            else {
                get_stamp_fmt_timestamp(block->output->stamp_fmt, datebuf, sizeof(datebuf));
            }
        }

        bool do_break = false;
        if (block->output != NULL) {
            /* write a real log entry */
            writeLogLine(block->output, datebuf, prg, pid, info, priority, facility, block->log_format, block->log_severity);

            /* write to stdout */
            char *line = build_log_line(prg, pid, info, block->log_format, datebuf, priority, facility, false, block->log_severity);
            printf("%s", line);
            free(line);

            /* iterate over all remote hosts */
            if(block->num_hosts) {
                cur_host = remote_hosts;
                while (cur_host != NULL) {
                    if (cur_host->hostname != NULL && cur_host->severity_level >= priority &&
                        isRemoteHostInConfigBlock(block->hosts, block->num_hosts, cur_host) ) {

                        /* if log format is not rfc3164 or rfc5424, use stamp_fmt */
                        const char *remote_timestamp_fmt = get_stamp_fmt_for_rfc_format(cur_host->format);
                        if (remote_timestamp_fmt != NULL) {
                            get_stamp_fmt_timestamp(remote_timestamp_fmt, datebuf, sizeof(datebuf));
                        }
                        else {
                            get_stamp_fmt_timestamp(block->output->stamp_fmt, datebuf, sizeof(datebuf));
                        }
                        sendRemote(prg, pid, info, cur_host, datebuf, priority, facility, block->log_severity);
                    }
                    cur_host = cur_host->next_host;
                }
            }

            if (block->brk) {
                do_break = true;
            }
        }
        if (block->command != NULL) {
            spawnCommand(block->command, datebuf, prg, info, -1);
            if (block->brk)
                do_break = true;
        }
        if (do_break) {
            break;
        }

        nextblock:

        block = block->next_block;
    }

    pcre2_match_data_free(match_data);
    return 0;
}

static int doLog(const char * fmt, ...)
{
    char infobuf[512];
    char pidbuf[16];
    va_list ap;
    pid_t pid = getpid();

    snprintf(pidbuf, sizeof(pidbuf), "%d", pid);

    va_start(ap, fmt);
    vsnprintf (infobuf, sizeof infobuf, fmt, ap);
    va_end(ap);

    return processLogLine(NULL, LOG_SYSLOG, "metalog", pidbuf, infobuf);
}

static void sanitize(char * const line_)
{
    register unsigned char *line = (unsigned char *) line_;

    while (*line != 0U) {
        /* replace control characters of the line */
        if (ISCTRLCODE(*line)) {
            /* eliminate a trailing control character (even '\n'), if it is the last one in this line */
            if (*(line + 1) == 0U) {
                *line = 0U;
            }
            else {
                /* substitude a control character if it is in the middle of the line */
                *line = NONPRINTABLE_SUSTITUTE_CHAR;
            }
        }
        line++;
    }
}

static int log_line(DataSource *source, char *buf)
{
    int logcode;
    const char *prg;
    char *info;
    const char *pid = NULL;

    sanitize(buf);
    if (parseLogLine(source->type, buf, &logcode, &prg, &pid, &info) < 0) {
        return -1;
    }
    return processLogLine(source, logcode, prg, pid, info);
}

static int log_kernel(DataSource *source, char *buf, int bsize)
{
    char *s = buf;
    int n = 0, start = 0;

    s = buf;
    while (n < bsize) {
        if (s[n] == '\n') {
            s[n] = '\0';
            log_line(source, &s[start]);
            start = n + 1;
        }
        n++;
    }

    /* we couldn't find any \n ???
       => invalidate this buffer */
    if (start == 0) {
        return 0;
    }

    return bsize - start;
}

static int process(int num_sockets)
{
    struct pollfd *fds, *first_source, *siglog;
    int nfds;
    int event;
    ssize_t rd;
    int ld;
    char (*buffer)[4096];
    DataSource **source_map;
    DataSource *s;

    if ((fds = wmalloc((num_sockets + 1) * sizeof *fds)) == NULL ||
        (buffer = wmalloc(num_sockets * sizeof *buffer)) == NULL ||
        (source_map = wmalloc(num_sockets * sizeof *source_map)) == NULL) {
        return -3;
    }

    siglog = first_source = NULL;
    nfds = 0;

    siglog = &fds[nfds];
    fds[nfds].fd = dolog_queue[0];
    fds[nfds].events = POLLIN | POLLERR | POLLHUP | POLLNVAL;
    fds[nfds].revents = 0;
    ++nfds;

    first_source = &fds[nfds];
    for (s = data_sources; s; s = s->next_source) {
        if (s->fd != -1) {
            struct pollfd *fd = &fds[nfds];
            assert(nfds <= num_sockets);
            source_map[fd - first_source] = s;
            s->bpos = 0;
            fd->fd = s->fd;
            fd->events = POLLIN | POLLERR | POLLHUP | POLLNVAL;
            fd->revents = 0;
            ++nfds;
        }
    }

    while (keep_running) {
        int si; /* source index */

        while (poll(fds, nfds, -1) < 0 && errno == EINTR && keep_running) {
            ;
        }

        /* Signal queue */
        if (siglog && siglog->revents) {
            event = siglog->revents;
            siglog->revents = 0;
            if (event != POLLIN) {
                warn("Signal queue socket error - aborting");
                close(siglog->fd);
                return -1;
            }

            signal_doLog_dequeue();
        }

        for (si = 0; si < num_sockets; si++) {
            struct pollfd *fd = &first_source[si];
            int event;
            if (!(event = fd->revents)) {
                continue;
            }
            s = source_map[si];
            fd->revents = 0;
            if (event != POLLIN) {
                warn("%s socket error - aborting", s->type == LOGLINETYPE_KLOG ? "Klog" : "Syslog");
                close(fd->fd);
                return -1;
            }

            if (s->semantics == SOCK_DGRAM) {
                /* Datagram socket (syslog): */
                /*   receive a single log line (datagram) and process it. receive one byte for '\0' */
                while (((rd = read(fd->fd, buffer[si],
                                   sizeof(buffer[si]) - 1)) < 0)
                       && (errno == EINTR)) {
                    ;
                }
                if (rd == -1) {
                    return -1;
                }
                buffer[si][rd] = '\0';
                log_line(s, buffer[si]);
            } else {
                /* STREAM_SOCKET (klog): */
                /*   receive a chunk of kernel log message... */
                while (((rd = read(fd->fd, &buffer[si][s->bpos],
                                   sizeof(buffer[si]) - s->bpos)) < 0)
                       && (errno == EINTR)) {
                    ;
                }
                if (rd == -1) {
                    return -1;
                }
                /* ... and process them line by line */
                rd += s->bpos;
                if ((ld = log_kernel(s, buffer[si], rd)) > 0) {
                    /* move remainder of a message to the beginning of the buffer
                       it'll be logged once we can read the whole line into buffer[1] */
                    memmove(buffer[si], &buffer[si][ld], s->bpos = rd - ld);
                }
                else {
                    s->bpos = 0;
                }
            }
        }
    }
    return 0;
}

static int delete_pid_file(const char * const pid_file)
{
    return pid_file ? unlink(pid_file) : 0;
}

static int update_pid_file(const char * const pid_file)
{
    int fd;
    FILE *fp;

    if (pid_file == NULL || *pid_file != '/') {
        return 0;
    }

    fd = open(pid_file, O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW, 0644);
    if (fd == -1) {
        goto err;
    }
    if (fchmod(fd, 0644)) {
        goto err;
    }

    fp = fdopen(fd, "w");
    if (!fp) {
        goto err;
    }
    if (fprintf(fp, "%lu\n", (unsigned long)getpid()) <= 0) {
        goto err;
    }
    if (ferror(fp)) {
        goto err;
    }
    if (fclose(fp)) {
        goto err;
    }

    return 0;

 err:
    warnp("pid file creation failed: %s", pid_file);
    return -1;
}

static void exit_hook(void)
{
    /* Flush all buffers just to be sure */
    synchronous = (sig_atomic_t) 1;
    flushAll();
    if (child > (pid_t) 0) {
        kill(child, SIGTERM);
    }
    delete_pid_file(pid_file);
    keep_running = false;
}

static void signal_doLog_queue(const char *fmt, const unsigned int pid, const int status)
{
    ssize_t ret;
    unsigned int fmt_len = (unsigned int)strlen(fmt);
    char buf[sizeof(pid) + sizeof(status) + sizeof(fmt_len)];
    memcpy(buf, &pid, sizeof(pid));
    memcpy(buf+sizeof(pid), &status, sizeof(status));
    memcpy(buf+sizeof(pid)+sizeof(status), &fmt_len, sizeof(fmt_len));
    ret = write(dolog_queue[1], buf, sizeof(buf));
    assert(ret == sizeof(buf));
    ret = write(dolog_queue[1], fmt, fmt_len);
    assert(ret == (ssize_t) fmt_len);
}

static void signal_doLog_dequeue(void)
{
    unsigned int pid, fmt_len;
    int status;
    char *buf;
    ssize_t ret;

    ret = read(dolog_queue[0], &pid, sizeof(pid));
    assert(ret == sizeof(pid));
    ret = read(dolog_queue[0], &status, sizeof(status));
    assert(ret == sizeof(status));
    ret = read(dolog_queue[0], &fmt_len, sizeof(fmt_len));
    assert(ret == sizeof(fmt_len));

    buf = malloc(fmt_len+1);
    assert(buf != NULL);
    ret = read(dolog_queue[0], buf, fmt_len);
    assert(ret == (ssize_t) fmt_len);
    buf[fmt_len] = '\0';

    ++spawn_recursion;
    doLog(buf, pid, status);
    --spawn_recursion;
    free(buf);
}

static void add_remote_host(RemoteHost **remote_hosts_head, const char *name, const char *hostname, const char *port, LogFormat format, int severity_level)
{
    if (hostname == NULL) {
        warn("Hostname for remote_host[%s] has to be set first", name);
        return;
    }

    RemoteHost *new_host = wmalloc(sizeof(RemoteHost));
    if (new_host == NULL) {
        err("Failed to allocate memory for remote host");
    }

    if (name != NULL) {
        new_host->name = wstrdup(name);
    }

    if (port == NULL) {
        new_host->port = wstrdup(DEFAULT_UPD_PORT);
    }
    else {
        new_host->port = wstrdup(port);
    }
    new_host->hostname = wstrdup(hostname);
    new_host->sock = -1;
    new_host->last_dns.tv_sec = 0;
    new_host->result = NULL;
    new_host->format = format;
    new_host->severity_level = severity_level;
    new_host->next_host = NULL;

    if (*remote_hosts_head == NULL) {
        *remote_hosts_head = new_host;
    }
    else {
        RemoteHost *current = *remote_hosts_head;
        while (current->next_host != NULL) {
            current = current->next_host;
        }
        current->next_host = new_host;
    }
}

static char *extract_remote_host_name(const char *const keyword, const char *const pattern)
{
    /* That must be the default remote host */
    if (strlen(keyword) == strlen(pattern)) {
        return strdup(DEFAULT_REMOTE_HOST_NAME);
    }

    const char *start = strchr(keyword, '[');
    const char *end = strchr(keyword, ']');

    if (start != NULL && end != NULL && end > start) {
        size_t length = end - start - 1;
        char *result = malloc(length + 1);
        if (result == NULL) {
            return NULL;
        }
        strncpy(result, start + 1, length);
        result[length] = '\0';
        return result;
    }

    return strdup(DEFAULT_REMOTE_HOST_NAME);
}

static RemoteHost *find_remote_host(RemoteHost **hosts, const char *name)
{
    RemoteHost *current = *hosts;
    while (current != NULL) {
        if (strcmp(current->name, name) == 0) {
            return current;
        }
        current = current->next_host;
    }
    return NULL;
}

static RemoteHost* find_or_add_remote_host(const char *name, const char *hostname, const char *port, int format, int severity_level) {
    RemoteHost *current_remote_host = find_remote_host(&remote_hosts, name);

    if (current_remote_host == NULL) {
        add_remote_host(&remote_hosts, name, hostname, port, format, severity_level);
        current_remote_host = find_remote_host(&remote_hosts, name);
    }

    return current_remote_host;
}

static int update_remote_host_field(char **field, const char *value) {
    free(*field);
    if ((*field = wstrdup(value)) == NULL) {
        return -3;
    }
    return 0;
}

static void free_remote_hosts(RemoteHost *remote_hosts_head)
{
    RemoteHost *current = remote_hosts_head;
    RemoteHost *next;

    while (current != NULL) {
        next = current->next_host;
        free(current->name);
        free(current->hostname);
        free(current->port);
        freeaddrinfo(current->result);
        free(current);
        current = next;
    }
}

static const char* get_stamp_fmt_for_rfc_format(LogFormat format)
{
    switch (format) {
        case RFC3164:
            return "%b %d %H:%M:%S";
        case RFC5424:
            return "%Y-%m-%dT%H:%M:%S.%3N%:z";
        default:
            return NULL;
    }
}

static bool isRemoteHostInConfigBlock(RemoteHost **hosts_list, int num_hosts, RemoteHost *host) {
    if (hosts_list == NULL || num_hosts == 0) {
        return false;
    }

    for (int i = 0; i < num_hosts; i++) {
        if (hosts_list[i] == host) {
            return true;
        }
    }
    return false;
}

static const char* build_priority_str(const int severity)
{
    switch (severity) {
        case LOG_EMERG:   return "EMERG";
        case LOG_ALERT:   return "ALERT";
        case LOG_CRIT:    return "CRIT";
        case LOG_ERR:     return "ERR";
        case LOG_WARNING: return "WARNING";
        case LOG_NOTICE:  return "NOTICE";
        case LOG_INFO:    return "INFO";
        case LOG_DEBUG:   return "DEBUG";
        default:          return "UNKNOWN";
    }
}

static char* build_log_line(const char * const prg, const char * const pid,
                            const char * const info, LogFormat format, const char * const datebuf,
                            const int priority, const int facility, bool print_hostname, bool log_severity)
{
    char *line = NULL;
    char hostname[HOST_NAME_MAX + 1] = {0};
    int pri = facility * 8 + priority;
    const char *prg_safe = (prg != NULL) ? prg : NILVALUE;
    const char *pid_safe = (pid != NULL) ? pid : NILVALUE;
    const char *datebuf_safe = (datebuf != NULL) ? datebuf : NILVALUE;

    get_hostname(hostname, sizeof(hostname), print_hostname);

    switch (format) {
        case LEGACY:
        case LEGACY_TIMESTAMP:
            if (log_severity) {
                if (datebuf == NULL || format == LEGACY) {
                    line = format_log_line("[%s][%s] %s\n", prg_safe, build_priority_str(priority), info);
                } else {
                    line = format_log_line("%s [%s][%s] %s\n", datebuf_safe, prg_safe, build_priority_str(priority), info);
                }
                break;
            }
            else {
                if (datebuf == NULL || format == LEGACY) {
                    line = format_log_line("[%s] %s\n", prg_safe, info);
                } else {
                    line = format_log_line("%s [%s] %s\n", datebuf_safe, prg_safe, info);
                }
                break;
            }

        case RFC3164:
            line = handle_rfc3164_format(pri, datebuf_safe, hostname, prg_safe, pid_safe, info, print_hostname);
            break;

        case RFC5424:
            line = handle_rfc5424_format(pri, datebuf_safe, hostname, prg_safe, pid_safe, info, print_hostname);
            break;

        default:
            err("Failed to set log format");
            return NULL;
    }

    return line;
}

static void get_hostname(char *hostname, size_t size, bool print_hostname) {
    if (print_hostname) {
        if (gethostname(hostname, size) != 0) {
            snprintf(hostname, size, "%s", NILVALUE);
        }
    }
}

static char* handle_rfc3164_format(int pri, const char *datebuf_safe, char *hostname, const char *prg_safe, const char *pid_safe, const char *info, bool print_hostname) {
    char *line;
    if (strcmp(prg_safe, "kernel") == 0) {
        if (print_hostname) {
            line = format_log_line("<%d>%s %s %s: %s\n", pri, datebuf_safe, hostname, prg_safe, info);
        } else {
            line = format_log_line("<%d>%s %s: %s\n", pri, datebuf_safe, prg_safe, info);
        }
    } else {
        if (print_hostname) {
            line = format_log_line("<%d>%s %s %s[%s]: %s\n", pri, datebuf_safe, hostname, prg_safe, pid_safe, info);
        } else {
            line = format_log_line("<%d>%s %s[%s]: %s\n", pri, datebuf_safe, prg_safe, pid_safe, info);
        }
    }
    return line;
}

static char* handle_rfc5424_format(int pri, const char *datebuf_safe, char *hostname, const char *prg_safe, const char *pid_safe, const char *info, bool print_hostname) {
    struct addrinfo hints = {0}, *res = NULL;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_CANONNAME;

    if (print_hostname) {
        if (getaddrinfo(hostname, NULL, &hints, &res) != 0) {
            snprintf(hostname, HOST_NAME_MAX + 1, "%s", NILVALUE);
        } else {
            snprintf(hostname, HOST_NAME_MAX + 1, "%s", res->ai_canonname);
        }
    }

    char *line;
    if (strcmp(prg_safe, "kernel") == 0) {
        if (print_hostname) {
            line = format_log_line("<%d>1 %s %s %s - - - %s%s\n", pri, datebuf_safe, hostname, prg_safe, BOM_UTF8, info);
        } else {
            line = format_log_line("<%d>1 %s %s - - - %s%s\n", pri, datebuf_safe, prg_safe, BOM_UTF8, info);
        }
    } else {
        if (print_hostname) {
            line = format_log_line("<%d>1 %s %s %s %s - - %s%s\n", pri, datebuf_safe, hostname, prg_safe, pid_safe, BOM_UTF8, info);
        } else {
            line = format_log_line("<%d>1 %s %s %s - - %s%s\n", pri, datebuf_safe, prg_safe, pid_safe, BOM_UTF8, info);
        }
    }

    if (res != NULL) {
        freeaddrinfo(res);
    }

    return line;
}

static char* format_log_line(const char *format, ...) {
    va_list args;
    va_start(args, format);
    size_t size = vsnprintf(NULL, 0, format, args) + 1;
    va_end(args);

    char *line = allocate_log_line(size);
    if (line == NULL) {
        return NULL;
    }

    va_start(args, format);
    vsnprintf(line, size, format, args);
    va_end(args);

    return line;
}

static char* allocate_log_line(size_t size) {
    char *line = (char *)malloc(size);
    if (line == NULL) {
        err("Failed to allocate memory for log line");
    }
    return line;
}

static LogFormat translate_log_format(const char * const format)
{
    static const LogFormatMapping log_format_mappings[] = {
        {"legacy", LEGACY},
        {"legacy_timestamp", LEGACY_TIMESTAMP},
        {"rfc3164", RFC3164},
        {"rfc5424", RFC5424}
    };
    static const size_t log_format_mappings_count = sizeof(log_format_mappings) / sizeof(log_format_mappings[0]);

    for (size_t i = 0; i < log_format_mappings_count; ++i) {
        if (strcmp(format, log_format_mappings[i].name) == 0) {
            return log_format_mappings[i].format;
        }
    }

    warn("Invalid log_format: %s - set default format\n", format);
    return RFC5424;
}

#ifndef __SANITIZE_ADDRESS__
__attribute__ ((noreturn))
#endif
static void metalog_signal_exit(int exit_status)
{
    exit_hook();
#ifndef __SANITIZE_ADDRESS__
    _exit(exit_status);
#endif
}

__attribute__ ((noreturn))
static void sigkchld(int sig)
{
    signal_doLog_queue("Process [%u] died with signal [%d]\n", (unsigned int) getpid(), sig);
    metalog_signal_exit(EXIT_FAILURE);
    keep_running = false;
}

static void sigchld(int sig)
{
    pid_t pid;
    signed char should_exit = 0;
    int child_status;

    (void) sig;
    while ((pid = waitpid((pid_t) -1, &child_status, WNOHANG)) > (pid_t) 0) {
        if (pid == child) {
            signal_doLog_queue("Klog child [%u] died.", (unsigned) pid, 0);
            should_exit = 1;
        }
        else {
            if (WIFEXITED(child_status) && WEXITSTATUS(child_status)) {
                signal_doLog_queue("Child [%u] exited with return code %u.",
                      (unsigned) pid, WEXITSTATUS(child_status));
            }
            else if (!WIFEXITED(child_status)) {
                signal_doLog_queue("Child [%u] caught signal %u.",
                      (unsigned) pid, WTERMSIG(child_status));
            }
            else if (verbose) {
                signal_doLog_queue("Child [%u] exited successfully.", (unsigned) pid, 0);
            }
        }
    }
    if (should_exit != 0) {
        child = (pid_t) 0;
        keep_running = false;
        metalog_signal_exit(EXIT_FAILURE);
    }
}

static void sigusr1(int sig)
{
    (void) sig;

    synchronous = (sig_atomic_t) 1;
    signal_doLog_queue("Got SIGUSR1 - enabling synchronous mode.", 0, 0);
    flushAll();
}

static void sigusr2(int sig)
{
    (void) sig;

    synchronous = (sig_atomic_t) 0;
    signal_doLog_queue("Got SIGUSR2 - disabling synchronous mode.", 0, 0);
}

static void setsignals(void)
{
    atexit(exit_hook);
    signal(SIGCHLD, sigchld);
    signal(SIGPIPE, sigkchld);
    signal(SIGHUP, sigkchld);
    signal(SIGTERM, sigkchld);
    signal(SIGQUIT, sigkchld);
    signal(SIGINT, sigkchld);
    signal(SIGUSR1, sigusr1);
    signal(SIGUSR2, sigusr2);
}

#ifndef HAVE_DAEMON
static int closedesc_all(const int closestdin)
{
    int fodder;

    if (closestdin != 0) {
        (void) close(0);
        if ((fodder = open("/dev/null", O_RDONLY)) == -1) {
            return -1;
        }
        (void) dup2(fodder, 0);
        if (fodder > 0) {
            (void) close(fodder);
        }
    }
    if ((fodder = open("/dev/null", O_WRONLY)) == -1) {
        return -1;
    }
    (void) dup2(fodder, 1);
    (void) dup2(1, 2);
    if (fodder > 2) {
        (void) close(fodder);
    }

    return 0;
}
#endif

static void dodaemonize(void)
{
    if (daemonize != 0) {
#ifndef HAVE_DAEMON
        pid_t child;
        if ((child = fork()) == (pid_t) -1) {
            warnp("Daemonization failed - fork");
            return;
        }
        else if (child != (pid_t) 0) {
            _exit(EXIT_SUCCESS);
        }
        else if (setsid() == (pid_t) -1) {
            errp("Daemonization failed : setsid");
        }
        (void) chdir("/");
        (void) closedesc_all(1);
#else
        if (daemon(0, 0)) {
            errp("Daemonization failed");
        }
#endif
    }
}

static void setgroup(void)
{
        if (group_name == NULL) {
            return;
        }
        struct group *g;
        errno = 0;
        if ((g = getgrnam(group_name)) == NULL) {
            if(errno == 0) {
                err("Failed to set group: group '%s' not found", group_name);
            }
            else {
                errp("Failed to set group");
            }
        }
        if (setgid(g->gr_gid) == -1) {
            errp("Failed to set group");
        }
}

__attribute__ ((noreturn))
static void help(void)
{
    const struct option *options = long_options;

    puts(PACKAGE " version " VERSION "\n");
    puts("Options:");
    do {
        printf("   -%c, --%s%s\n", options->val, options->name,
               options->has_arg ? " <opt>" : "");
        options++;
    } while (options->name != NULL);
    exit(EXIT_SUCCESS);
}

static void parseOptions(int argc, char *argv[])
{
    int fodder;
    int option_index = 0;

    while ((fodder =  getopt_long(argc, argv, GETOPT_OPTIONS,
                                  long_options, &option_index)) != -1) {
        switch (fodder) {
        case 'a' :
            synchronous = (sig_atomic_t) 0;
            break;
        case 'B' :
            daemonize = 1;
            break;
#ifdef HAVE_KLOGCTL
        case 'c' :
            console_level = atoi(optarg);
            if (console_level < MIN_CONSOLE_LEVEL ||
                console_level > MAX_CONSOLE_LEVEL)
                err("Invalid console level");
            break;
#endif
        case 'C' :
            config_file = xstrdup(optarg);
            break;
        case 'g' :
            group_name = xstrdup(optarg);
            break;
        case 'v' :
            ++verbose;
            break;
        case 'N' :
            do_kernel_log = false;
            break;
        case 'V' :
            puts(PACKAGE " version " VERSION);
            exit(EXIT_SUCCESS);
        case 'h' :
            help();
        case 'p' :
            pid_file = xstrdup(optarg);
            break;
        case 'S' :
            sock_name = xstrdup(optarg);
            break;
        case 's' :
            break;
        case 't' :
            test_config = 1;
            break;
        case ':' :
            err("Option '%c' is missing parameter", optopt);
        case '?':
            err("Unknown option '%c' or argument missing", optopt);
        default :
            err("Unknown option '%c'", optopt);
        }
    }
}

static void checkRoot(void)
{
    if (geteuid() != (uid_t) 0) {
        err("Sorry, you must be root to launch this program");
    }
}

static void free_resources(void)
{
        free_remote_hosts(remote_hosts);
        free_data_sources(&data_sources);
}

static void compile_regexes(void)
{
    pcre_matches = pcre2_match_data_create(1, NULL);
    re_compressed = wpcre2_compile(COMPRESSED_REGEX, 0);
    re_conffile = wpcre2_compile(CONFFILE_REGEX, 0);
    if (!pcre_matches || !re_compressed || !re_conffile) {
        err("Compiling regexes");
    }
}

static void free_regexes(void)
{
    if (pcre_matches) {
        pcre2_match_data_free(pcre_matches);
    }
    if (re_compressed) {
        pcre2_code_free(re_compressed);
    }
    if (re_conffile) {
        pcre2_code_free(re_conffile);
    }
}

int main(int argc, char *argv[])
{
    int ret;
    int num_sockets;

    compile_regexes();
    parseOptions(argc, argv);
    if (do_kernel_log) {
        add_data_source(LOGLINETYPE_KLOG, NULL, false);
    }
    add_data_source(LOGLINETYPE_SYSLOG, sock_name, true);
    ret = configParser(config_file);
    if (test_config) {
        return ret;
    }
    if (ret < 0) {
        free_resources();
        err("Bad configuration file");
    }
    checkRoot();
    setgroup();
    dodaemonize();
    setsignals();
    if (update_pid_file(pid_file)) {
        free_resources();
        return -1;
    }
    clearargs(argc, argv);
    setprogname(PROGNAME_MASTER);
    if ((num_sockets = getDataSources()) < 0) {
        free_resources();
        err("Unable to bind sockets");
    }

    ret = process(num_sockets);
    free_resources();
    free_regexes();
    return ret;
}
