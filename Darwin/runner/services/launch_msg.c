// The interface to launchd before launch_activate_socket(3), whose values are XPC objects.
#include "runner/filesystem/descriptors.h"
#include "runner/services/jobs.h"
#include "runner/shim.h"
#include "shared/credentials.h"

#include <errno.h>
#include <string.h>

// Stands for the domain of the daemons.
enum { SYSTEM_DOMAIN = -1 };

static xpc_object_t create_errno(int error) XPC_RETURNS_RETAINED {
    return xpc_uint64_create((uint64_t)error);
}

static xpc_object_t create_request(const char *verb, const char *label) XPC_RETURNS_RETAINED {
    uid_t uid = darwin_cred_current()->uid;
    xpc_object_t request = xpc_dictionary_create_empty();
    xpc_dictionary_set_string(request, "launchd", verb);
    xpc_dictionary_set_int64(request, "domain", uid ? (int64_t)uid : SYSTEM_DOMAIN);
    if (label) {
        xpc_dictionary_set_string(request, "label", label);
    }
    return request;
}

// Consumes `request`.
static xpc_object_t perform(xpc_object_t request) XPC_RETURNS_RETAINED {
    xpc_object_t reply = darwin_launchd_request(request);
    xpc_release(request);
    return reply;
}

static xpc_object_t perform_verb(const char *verb, xpc_object_t label) XPC_RETURNS_RETAINED {
    if (xpc_get_type(label) != XPC_TYPE_STRING) {
        return create_errno(EINVAL);
    }
    xpc_object_t reply = perform(create_request(verb, xpc_string_get_string_ptr(label)));
    if (!reply) {
        return create_errno(errno);
    }
    xpc_release(reply);
    return create_errno(0);
}

static xpc_object_t start_job(xpc_object_t label) XPC_RETURNS_RETAINED {
    return perform_verb("kickstart", label);
}

static xpc_object_t stop_job(xpc_object_t label) XPC_RETURNS_RETAINED {
    return perform_verb("stop", label);
}

static xpc_object_t remove_job(xpc_object_t label) XPC_RETURNS_RETAINED {
    return perform_verb("bootout", label);
}

static xpc_object_t submit_job(xpc_object_t definition) XPC_RETURNS_RETAINED {
    if (xpc_get_type(definition) == XPC_TYPE_ARRAY) {
        xpc_object_t results = xpc_array_create_empty();
        for (size_t i = 0; i < xpc_array_get_count(definition); ++i) {
            xpc_object_t result = submit_job(xpc_array_get_value(definition, i));
            xpc_array_append_value(results, result);
            xpc_release(result);
        }
        return results;
    }
    xpc_object_t request = create_request("bootstrap", nullptr);
    xpc_dictionary_set_value(request, "definition", definition);
    xpc_object_t reply = perform(request);
    if (!reply) {
        return create_errno(errno);
    }
    xpc_release(reply);
    return create_errno(0);
}

static void describe(xpc_object_t job, xpc_object_t description) {
    xpc_dictionary_set_string(job, "Label", xpc_dictionary_get_string(description, "label"));
    xpc_dictionary_set_int64(job, "LastExitStatus", xpc_dictionary_get_int64(description, "status"));
    if (xpc_dictionary_get_value(description, "pid")) {
        xpc_dictionary_set_int64(job, "PID", xpc_dictionary_get_int64(description, "pid"));
    }
}

static xpc_object_t copy_definition(xpc_object_t reply) XPC_RETURNS_RETAINED {
    xpc_object_t definition = xpc_dictionary_get_dictionary(reply, "definition");
    xpc_object_t job = definition ? xpc_copy(definition) : xpc_dictionary_create_empty();
    describe(job, reply);
    return job;
}

static xpc_object_t copy_job(xpc_object_t label) XPC_RETURNS_RETAINED {
    if (xpc_get_type(label) != XPC_TYPE_STRING) {
        return create_errno(EINVAL);
    }
    xpc_object_t reply = perform(create_request("job", xpc_string_get_string_ptr(label)));
    if (!reply) {
        return create_errno(errno);
    }
    xpc_object_t job = copy_definition(reply);
    xpc_release(reply);
    return job;
}

static xpc_object_t copy_jobs(void) XPC_RETURNS_RETAINED {
    xpc_object_t reply = perform(create_request("jobs", nullptr));
    if (!reply) {
        return create_errno(errno);
    }
    xpc_object_t jobs = xpc_dictionary_create_empty();
    xpc_object_t descriptions = xpc_dictionary_get_array(reply, "jobs");
    for (size_t i = 0; descriptions && i < xpc_array_get_count(descriptions); ++i) {
        xpc_object_t job = xpc_dictionary_create_empty();
        describe(job, xpc_array_get_value(descriptions, i));
        xpc_dictionary_set_value(jobs, xpc_dictionary_get_string(job, "Label"), job);
        xpc_release(job);
    }
    xpc_release(reply);
    return jobs;
}

static xpc_object_t check_in(void) XPC_RETURNS_RETAINED {
    xpc_object_t reply = perform(create_request("checkin", nullptr));
    if (!reply) {
        return create_errno(errno);
    }
    xpc_object_t job = copy_definition(reply);
    xpc_dictionary_set_value(job, "Sockets", xpc_dictionary_get_value(reply, "sockets"));
    // Only connections can receive for the Mach services of a job.
    xpc_dictionary_set_value(job, "MachServices", nullptr);
    xpc_release(reply);
    return job;
}

static xpc_object_t shim_launch_msg(xpc_object_t message) XPC_RETURNS_RETAINED {
    static const struct {
        const char *name;
        xpc_object_t (*perform)(xpc_object_t argument);
    } verbs[] = {
        {"SubmitJob", submit_job}, {"RemoveJob", remove_job}, {"StartJob", start_job},
        {"StopJob", stop_job},     {"GetJob", copy_job},
    };

    if (message && xpc_get_type(message) == XPC_TYPE_STRING) {
        const char *name = xpc_string_get_string_ptr(message);
        return !strcmp(name, "CheckIn") ? check_in() : !strcmp(name, "GetJobs") ? copy_jobs() : create_errno(EINVAL);
    }
    if (message && xpc_get_type(message) == XPC_TYPE_DICTIONARY) {
        for (size_t i = 0; i < sizeof(verbs) / sizeof(*verbs); ++i) {
            xpc_object_t argument = xpc_dictionary_get_value(message, verbs[i].name);
            if (argument) {
                return verbs[i].perform(argument);
            }
        }
    }
    return create_errno(EINVAL);
}
DARWIN_SHIM(launch_msg)

static int shim_launch_data_get_fd(xpc_object_t descriptor) {
    return darwin_fd_created(xpc_fd_dup(descriptor));
}
DARWIN_SHIM(launch_data_get_fd)
