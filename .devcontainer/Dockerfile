FROM espressif/idf:v5.5.5

# The base image ships a non-root "ubuntu" user (UID 1000). devcontainer.json runs
# as that user so the container does not write root-owned files into the
# bind-mounted project; "updateRemoteUserUID" adapts its UID/GID to the host user.
# Group membership gives access to serial ports.
RUN usermod -aG dialout ubuntu

# The image sets up the IDF environment only in its ENTRYPOINT, which
# devcontainers override. Source export.sh from the shell startup files instead.
RUN printf '%s\n' '. /opt/esp/idf/export.sh >/dev/null 2>&1' > /etc/profile.d/idf.sh \
    && printf '%s\n' '. /etc/profile.d/idf.sh' >> /etc/bash.bashrc
