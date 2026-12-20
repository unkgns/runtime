// Licensed to the .NET Foundation under one or more agreements.
// The .NET Foundation licenses this file to you under the MIT license.

using System.Diagnostics;
using System.IO;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

namespace System
{
    // Provides Horizon OS (Nintendo Switch homebrew) support for System.Console.
    // Horizon has no interactive tty / termios or terminal cursor-tracking state;
    // standard streams read/write the underlying newlib / host mirror descriptors directly.
    internal static partial class ConsolePal
    {
        public static Stream OpenStandardInput() =>
            new UnixConsoleStream(Interop.Sys.FileDescriptors.STDIN_FILENO, FileAccess.Read);

        public static Stream OpenStandardOutput() =>
            new UnixConsoleStream(Interop.Sys.FileDescriptors.STDOUT_FILENO, FileAccess.Write);

        public static Stream OpenStandardError() =>
            new UnixConsoleStream(Interop.Sys.FileDescriptors.STDERR_FILENO, FileAccess.Write);

        public static Encoding InputEncoding => GetConsoleEncoding();

        public static Encoding OutputEncoding => GetConsoleEncoding();

        internal static TextReader GetOrCreateReader()
        {
            Stream inputStream = OpenStandardInput();
            return inputStream == Stream.Null ?
                StreamReader.Null :
                new StreamReader(
                    stream: inputStream,
                    encoding: Console.InputEncoding,
                    detectEncodingFromByteOrderMarks: false,
                    bufferSize: Console.ReadBufferSize,
                    leaveOpen: true);
        }

        public static bool KeyAvailable => false;

        public static ConsoleKeyInfo ReadKey(bool intercept) => throw new PlatformNotSupportedException();

        public static bool TreatControlCAsInput
        {
            get => throw new PlatformNotSupportedException();
            set => throw new PlatformNotSupportedException();
        }

        public static ConsoleColor ForegroundColor
        {
            get => throw new PlatformNotSupportedException();
            set => throw new PlatformNotSupportedException();
        }

        public static ConsoleColor BackgroundColor
        {
            get => throw new PlatformNotSupportedException();
            set => throw new PlatformNotSupportedException();
        }

        public static void ResetColor() => throw new PlatformNotSupportedException();

        public static bool NumberLock => throw new PlatformNotSupportedException();

        public static bool CapsLock => throw new PlatformNotSupportedException();

        public static int CursorSize
        {
            get => 100;
            set => throw new PlatformNotSupportedException();
        }

        public static string Title
        {
            get => throw new PlatformNotSupportedException();
            set => throw new PlatformNotSupportedException();
        }

        public static void Beep() => throw new PlatformNotSupportedException();

        public static void Beep(int frequency, int duration) => throw new PlatformNotSupportedException();

        public static void Clear() => throw new PlatformNotSupportedException();

        public static void SetCursorPosition(int left, int top) => throw new PlatformNotSupportedException();

        public static bool IsInputRedirectedCore() => true;

        public static bool IsOutputRedirectedCore() => true;

        public static bool IsErrorRedirectedCore() => true;

        public static int BufferWidth
        {
            get => WindowWidth;
            set => throw new PlatformNotSupportedException();
        }

        public static int BufferHeight
        {
            get => WindowHeight;
            set => throw new PlatformNotSupportedException();
        }

        public static int LargestWindowWidth => WindowWidth;

        public static int LargestWindowHeight => WindowHeight;

        public static int WindowLeft
        {
            get => 0;
            set => throw new PlatformNotSupportedException();
        }

        public static int WindowTop
        {
            get => 0;
            set => throw new PlatformNotSupportedException();
        }

        public static int WindowWidth
        {
            get => throw new PlatformNotSupportedException();
            set => throw new PlatformNotSupportedException();
        }

        public static int WindowHeight
        {
            get => throw new PlatformNotSupportedException();
            set => throw new PlatformNotSupportedException();
        }

        public static void SetWindowSize(int width, int height) => throw new PlatformNotSupportedException();

        public static bool CursorVisible
        {
            get => throw new PlatformNotSupportedException();
            set => throw new PlatformNotSupportedException();
        }

        public static (int Left, int Top) GetCursorPosition() => throw new PlatformNotSupportedException();

        private static Encoding GetConsoleEncoding()
        {
            Encoding? enc = EncodingHelper.GetEncodingFromCharset();
            return enc != null ?
                enc.RemovePreamble() :
                Encoding.Default;
        }

        public static void MoveBufferArea(int sourceLeft, int sourceTop, int sourceWidth, int sourceHeight, int targetLeft, int targetTop) =>
            throw new PlatformNotSupportedException();

        public static void MoveBufferArea(int sourceLeft, int sourceTop, int sourceWidth, int sourceHeight, int targetLeft, int targetTop, char sourceChar, ConsoleColor sourceForeColor, ConsoleColor sourceBackColor) =>
            throw new PlatformNotSupportedException();

        public static void SetBufferSize(int width, int height) => throw new PlatformNotSupportedException();

        public static void SetConsoleInputEncoding(Encoding enc)
        {
            // No-op: there is no terminal console encoding on Horizon.
        }

        public static void SetConsoleOutputEncoding(Encoding enc)
        {
            // No-op: there is no terminal console encoding on Horizon.
        }

        public static void SetWindowPosition(int left, int top) => throw new PlatformNotSupportedException();

        internal static void EnsureConsoleInitialized()
        {
        }

        private static unsafe int Read(SafeFileHandle fd, Span<byte> buffer)
        {
            fixed (byte* bufPtr = buffer)
            {
                int result = Interop.CheckIo(Interop.Sys.Read(fd, bufPtr, buffer.Length));
                Debug.Assert(result <= buffer.Length);
                return result;
            }
        }

        // Do not lock Console.Out here: Horizon has no terminal cursor/color state to
        // synchronize across Console.* APIs, and locking the replaceable Console.Out
        // property from inside the bottom-level ConsoleStream.Write inverts lock order
        // whenever a caller writes to a saved inner Console.Out after Console.SetOut.
        internal static void WriteFromConsoleStream(SafeFileHandle fd, ReadOnlySpan<byte> buffer)
        {
            EnsureConsoleInitialized();
            Write(fd, buffer);
        }

        private static unsafe void Write(SafeFileHandle fd, ReadOnlySpan<byte> buffer)
        {
            fixed (byte* p = buffer)
            {
                byte* bufPtr = p;
                int count = buffer.Length;
                while (count > 0)
                {
                    int bytesWritten = Interop.Sys.Write(fd, bufPtr, count);
                    if (bytesWritten < 0)
                    {
                        Interop.ErrorInfo errorInfo = Interop.Sys.GetLastErrorInfo();
                        if (errorInfo.Error == Interop.Error.EPIPE)
                        {
                            return;
                        }
                        else if (errorInfo.Error == Interop.Error.EAGAIN)
                        {
                            Interop.Sys.Poll(fd, Interop.PollEvents.POLLOUT, Timeout.Infinite, out _);
                            continue;
                        }
                        else
                        {
                            throw Interop.GetExceptionForIoErrno(errorInfo);
                        }
                    }

                    count -= bytesWritten;
                    bufPtr += bytesWritten;
                }
            }
        }
    }
}
