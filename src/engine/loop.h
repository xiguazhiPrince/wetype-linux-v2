#ifndef WETYPE_ENGINE_LOOP_H
#define WETYPE_ENGINE_LOOP_H

/*
 * 宿主驱动引擎的 asio io_context。
 *
 * 官方 App 有自己的 run loop；宿主是没有事件循环的 CLI，如果不驱动，
 * 引擎 post 到 io_context 的异步任务永远不会完成，process_input 会卡在
 * AsyncTaskWrapper::Wait 的 condition_variable 上。
 *
 * 这里在 create_session 之后给 IOServices 的每个 service 起一个线程，
 * 循环调用引擎内联的 asio::io_context::run()（0x100809640）。
 * 线程 detach，进程 _exit 时由内核回收。
 */
void wengine_start_io_loops(void);

#endif
