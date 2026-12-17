/* The arguments of SSH for remote-client.

Copyright (C) 2026 Free Software Foundation, Inc.

This file is part of GNU Emacs.

GNU Emacs is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or (at
your option) any later version.

GNU Emacs is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with GNU Emacs.  If not, see <https://www.gnu.org/licenses/>.  */

#include <config.h>

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "progname.h"
#include "sshargs.h"

static int copy_args (const char *const *, const char **);
static bool remote_valid_p (const struct rc_ssh_remote *);
static void program_word (const char *, const char *, char *, size_t);

/* The size of a program in the remote command, with its two single
   quotes and its null byte.  */
enum { PROGRAM_WORD_SIZE = RC_SSH_PROGRAM_MAX + 3 };

/* The parts of the remote command: the option of the relay, the
   --listen, the form that gives the socket, and the rest.  The program
   of the relay comes first, and the emacsclient program comes after
   command_eval.  */
static const char command_relay[] = " --relay";
static const char command_eval[] = " \"$(";
static const char command_form[] = " --eval '";
static const char command_end[] = "' | tr -d '\"')\"";

/* The names of the programs with no option: the shell of the host
   finds them in its PATH.  */
static const char default_emacsclient[] = "emacsclient";

/* The form that starts a session, and the form that resumes the
   session of a name.  */
static const char start_form[] = "(remote-display-start)";
static const char resume_form[] = "(remote-display-resume \"%s\")";

bool
rc_ssh_session_name_p (const char *name)
{
  size_t length = strspn (name, "abcdefghijklmnopqrstuvwxyz"
			  "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-");
  return length >= 1 && length <= RC_SESSION_NAME_MAX && !name[length];
}

bool
rc_ssh_program_p (const char *program)
{
  size_t length = 0;
  for (; program[length]; length++)
    {
      unsigned char byte = program[length];
      if (byte == '\'' || byte < 0x20 || byte == 0x7f)
	return false;
    }
  return length >= 1 && length <= RC_SSH_PROGRAM_MAX;
}

bool
rc_ssh_remote_command (const struct rc_ssh_remote *remote,
		       char command[RC_SSH_COMMAND_SIZE])
{
  if (!remote_valid_p (remote))
    return false;
  static_assert (PROGRAM_WORD_SIZE + sizeof command_relay
		 + sizeof " --listen=" + RC_LISTEN_TEXT_SIZE
		 + sizeof command_eval + PROGRAM_WORD_SIZE
		 + sizeof command_form + sizeof resume_form
		 + RC_SESSION_NAME_MAX + sizeof command_end
		 <= RC_SSH_COMMAND_SIZE,
		 "RC_SSH_COMMAND_SIZE is too small");
  char relay[PROGRAM_WORD_SIZE], emacsclient[PROGRAM_WORD_SIZE];
  program_word (remote->relay, RC_PROGRAM, relay, sizeof relay);
  program_word (remote->emacsclient, default_emacsclient, emacsclient,
		sizeof emacsclient);
  char listen[sizeof " --listen=" + RC_LISTEN_TEXT_SIZE] = "";
  if (remote->spec)
    {
      char format[RC_LISTEN_TEXT_SIZE];
      rc_listen_spec_format (remote->spec, format);
      snprintf (listen, sizeof listen, " --listen=%s", format);
    }
  char form[sizeof resume_form + RC_SESSION_NAME_MAX];
  if (remote->session)
    snprintf (form, sizeof form, resume_form, remote->session);
  else
    snprintf (form, sizeof form, "%s", start_form);
  snprintf (command, RC_SSH_COMMAND_SIZE, "%s%s%s%s%s%s%s%s", relay,
	    command_relay, listen, command_eval, emacsclient, command_form,
	    form, command_end);
  return true;
}

/* Return true if the session and the programs of REMOTE are safe in
   the remote command.  A member that is NULL is safe.  */
static bool
remote_valid_p (const struct rc_ssh_remote *remote)
{
  return ((!remote->session || rc_ssh_session_name_p (remote->session))
	  && (!remote->relay || rc_ssh_program_p (remote->relay))
	  && (!remote->emacsclient
	      || rc_ssh_program_p (remote->emacsclient)));
}

/* Write the word of the shell that runs PROGRAM to WORD of SIZE bytes:
   PROGRAM in single quotes, so the shell interprets no byte of it.
   With PROGRAM NULL, the word is NAME, a name with no special
   character.  */
static void
program_word (const char *program, const char *name, char *word, size_t size)
{
  if (program)
    snprintf (word, size, "'%s'", program);
  else
    snprintf (word, size, "%s", name);
}

int
rc_ssh_bootstrap_args (const char *ssh, const char *host,
		       const char *command,
		       const char *args[RC_SSH_ARGS_SIZE])
{
  const char *list[] = { ssh, "--", host, command, NULL };
  static_assert (sizeof list / sizeof *list <= RC_SSH_ARGS_SIZE,
		 "RC_SSH_ARGS_SIZE is too small");
  return copy_args (list, args);
}

int
rc_ssh_config_args (const char *ssh, const char *host,
		    const char *args[RC_SSH_ARGS_SIZE])
{
  const char *list[] = { ssh, "-G", "--", host, NULL };
  static_assert (sizeof list / sizeof *list <= RC_SSH_ARGS_SIZE,
		 "RC_SSH_ARGS_SIZE is too small");
  return copy_args (list, args);
}

/* Copy the arguments of LIST and its null pointer to ARGS.  Return the
   number of arguments.  */
static int
copy_args (const char *const *list, const char **args)
{
  int count = 0;
  for (; list[count]; count++)
    args[count] = list[count];
  args[count] = NULL;
  return count;
}
