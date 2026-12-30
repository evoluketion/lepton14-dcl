// A Transport for the JVM, whose own sockets can't carry file descriptors.
#include <jni.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

JNIEXPORT jint JNICALL Java_dcl_secondscreen_TestSocket_connect(JNIEnv *env, jclass c, jstring path)
{
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    const char *text = (*env)->GetStringUTFChars(env, path, NULL);
    strncpy(address.sun_path, text, sizeof(address.sun_path) - 1);
    (*env)->ReleaseStringUTFChars(env, path, text);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    return connect(fd, (struct sockaddr *)&address, sizeof(address)) ? -1 : fd;
}

JNIEXPORT jint JNICALL Java_dcl_secondscreen_TestSocket_send(JNIEnv *env, jclass c, jint fd, jbyteArray data, jint attached)
{
    jsize length = (*env)->GetArrayLength(env, data);
    jbyte *bytes = (*env)->GetByteArrayElements(env, data, NULL);
    struct iovec part = { bytes, length };
    char control[CMSG_SPACE(sizeof(int))] = { 0 };
    struct msghdr message = { .msg_iov = &part, .msg_iovlen = 1 };
    if (attached >= 0) {
        message.msg_control = control;
        message.msg_controllen = sizeof(control);
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &attached, sizeof(int));
    }
    ssize_t sent = sendmsg(fd, &message, MSG_NOSIGNAL);
    (*env)->ReleaseByteArrayElements(env, data, bytes, JNI_ABORT);
    return sent;
}

JNIEXPORT jint JNICALL Java_dcl_secondscreen_TestSocket_receive(JNIEnv *env, jclass c, jint fd, jbyteArray data)
{
    jbyte bytes[4096];
    ssize_t length = read(fd, bytes, sizeof(bytes));
    if (length > 0) (*env)->SetByteArrayRegion(env, data, 0, length, bytes);
    return length;
}
