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

/* "emacs-remote-client --ssh HOST" runs SSH two times.  The bootstrap runs
   the remote command on HOST: it starts a session and its relay, and
   SSH gives the line of the relay to the client.  "ssh -G HOST" gives
   the configuration of HOST, so the client finds the name that SSH
   connects to.

   "--" comes before HOST, so a HOST that starts with "-" is not an
   option of SSH.  */

#ifndef REMOTE_CLIENT_SSHARGS_H
#define REMOTE_CLIENT_SSHARGS_H

#include <stdbool.h>

#include "listenspec.h"

/* The most arguments, with the null pointer at the end.  */
enum { RC_SSH_ARGS_SIZE = 16 };

/* The longest name of a session, with no null byte.  */
enum { RC_SESSION_NAME_MAX = 32 };

/* The longest name of a program on the host, with no null byte.  */
enum { RC_SSH_PROGRAM_MAX = 255 };

/* The size of a buffer for the remote command, with its null byte.
   Each of the two programs can have two single quotes.  */
enum { RC_SSH_COMMAND_SIZE = (128 + sizeof " --listen="
			      + RC_LISTEN_TEXT_SIZE + RC_SESSION_NAME_MAX
			      + 2 * (RC_SSH_PROGRAM_MAX + 2)) };

/* Return true if NAME can be the name of a session: 1 to
   RC_SESSION_NAME_MAX letters, digits, and "-" characters.  Such a
   name is safe in single quotes of the shell and in a string of
   Lisp.  */
extern bool rc_ssh_session_name_p (const char *name);

/* Return true if PROGRAM can be the name of a program on the host: 1
   to RC_SSH_PROGRAM_MAX bytes, and no byte is a single quote, a
   control character, or DEL.  Such a name is safe in single quotes of
   a POSIX shell: the shell runs the program of that name, and
   interprets no byte of it.  Thus the shell expands no "~" and no
   variable in the name.  The remote command needs a POSIX shell on
   the host for its other parts also.  The name can be a file name
   with directories, or a name that the shell finds in the PATH of the
   host.  */
extern bool rc_ssh_program_p (const char *program);

/* What the remote command of the bootstrap does on the host.  With
   SESSION NULL, the command starts a new session in the Emacs server
   of the host.  Else it resumes the open session SESSION.  With SPEC,
   the relay listens at the place of SPEC.  With NULL, it listens on
   the server address of $SSH_CONNECTION.  RELAY is the program that
   is the relay on the host, and EMACSCLIENT is the emacsclient of the
   host.  With NULL, the command runs the program of the usual name,
   which the shell finds in the PATH of the host.  A struct with only
   zero bytes is the default of each member.  */
struct rc_ssh_remote
{
  const struct rc_listen_spec *spec;
  const char *session;
  const char *relay;
  const char *emacsclient;
};

/* Write the remote command of REMOTE and a null byte to COMMAND, and
   return true.  The command gives the socket of the session to the
   relay.  The format of a spec is safe in a shell.  Return false, and
   write nothing, if rc_ssh_session_name_p does not accept the session
   of REMOTE, or rc_ssh_program_p does not accept one of its programs:
   the command must not get an unsafe name, also if a caller did not
   check it.  */
extern bool rc_ssh_remote_command (const struct rc_ssh_remote *remote,
				   char command[RC_SSH_COMMAND_SIZE]);

/* Put the arguments of the bootstrap on HOST with the program SSH and
   the remote command COMMAND in ARGS, and a null pointer after them.
   Return their number.  */
extern int rc_ssh_bootstrap_args (const char *ssh, const char *host,
				  const char *command,
				  const char *args[RC_SSH_ARGS_SIZE]);

/* Put the arguments of "ssh -G HOST" with the program SSH in ARGS, and
   a null pointer after them.  Return their number.  */
extern int rc_ssh_config_args (const char *ssh, const char *host,
			       const char *args[RC_SSH_ARGS_SIZE]);

#endif /* REMOTE_CLIENT_SSHARGS_H */
