// 高铁订票程序的设计与并发抢票测试
// macOS:   clang++ -std=c++17 -O2 -pthread railtest.cpp -o rail
// Windows: cl /std:c++17 /EHsc /utf-8 /O2 /Fe:rail.exe railtest.cpp
// MinGW:   g++ -std=c++17 -O2 -pthread railtest.cpp -o rail.exe
// 默认进入交互界面。--demo 运行售票验票示例，--bench 测速，--segments 核验分段售票。
#include <algorithm>
#include <array>
#include <csignal>
#include <cstdio>
#include <iterator>
#include <memory>
#include <sstream>
#include <atomic>
#include <chrono>
#include <future>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <conio.h>
#else
#include <poll.h>
#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#endif

using namespace std;

// 一、列车、乘客、车票与座位

// 正式实验及交互式抢票共用同一组参数。手动购票另用小样例。
constexpr int testSeats = 576;
constexpr int testPassengers = 10000;

struct Stop {
    std::string name;
    int arrival;      // 距当天 00:00 的分钟数
    int departure;
};

struct Passenger {
    int id = 0;
    std::string name;
    std::string identity;
    std::string phone;
    std::vector<std::pair<std::string, int>> tickets;  // 每张已购车票的车次和票号
    std::mutex ticketLock;  // 同一乘客可以同时购买不同车次的车票
};

struct Ticket {
    int number;
    std::string train;
    int passengerId;
    std::string passengerName;
    int seat;  // 内部下标从 0 开始，票面座位号从 1 开始。
    int from;
    int to;
    int departure;
    int arrival;
    int boardedAt = -1;
};

struct Seat {
    std::string train;
    std::vector<int> occupied;  // 下标 k 表示从第 k 站到第 k+1 站，0 表示空闲。
};

struct Booking {
    int ticketNumber;  // 0 表示没有买到票
    int seatNumber;    // 成功时从 1 开始编号
};

// 正常座位表和无锁测试表共用相同的顺序查找逻辑。
template<class SeatType>
inline int findSeat(const std::vector<SeatType>& seats, int from, int to, int selected = 0) {
    if (seats.empty() || from < 0 || to <= from ||
        to > static_cast<int>(seats.front().occupied.size())) return -1;
    int seatCount = static_cast<int>(seats.size());
    if (selected < 0 || selected > seatCount) return -1;
    int first = selected == 0 ? 0 : selected - 1;
    int end = selected == 0 ? seatCount : selected;
    for (int i = first; i < end; ++i) {
        int segment = from;
        // 如果遇到已占用的区段，就检查下一个座位。
        while (segment < to && seats[i].occupied[segment] == 0) {
            ++segment;
        }
        if (segment == to) return i;
    }
    return -1;
}

class Train {
public:
    Train(std::string trainNumber, std::vector<Stop> route, int seatCount)
        : number(std::move(trainNumber)), stops(std::move(route)) {
        if (stops.size() < 2 || seatCount <= 0) {
            throw std::invalid_argument("车站或座位数量无效");
        }
        seats.assign(seatCount, Seat{number, std::vector<int>(stops.size() - 1, 0)});
        for (int i = 0; i + 1 < static_cast<int>(stops.size()); ++i) {
            edges.push_back({i, i + 1});
        }
    }

    void showRoute() const {
        std::cout << number << " 线路";
        for (const auto& edge : edges) {
            std::cout << "  " << stops[edge.first].name << " → " << stops[edge.second].name;
        }
        std::cout << '\n';
    }

    // 可选座位只用于界面显示。出票时必须在锁内重新检查。
    std::vector<int> availableSeats(int from, int to) const {
        std::lock_guard<std::mutex> lock(bookingLock);
        std::vector<int> result;
        for (int number = 1; number <= static_cast<int>(seats.size()); ++number) {
            if (findSeat(seats, from, to, number) >= 0) result.push_back(number);
        }
        return result;
    }

    // 竞态演示只改副本，不能覆盖正常购票记录。
    std::vector<Seat> copySeats() const {
        std::lock_guard<std::mutex> lock(bookingLock);
        return seats;
    }

    // 指定票面座位号时只检查该座位，0 表示按顺序自动分配。
    Booking sell(Passenger& passenger, int from, int to, int selected = 0) {
        std::lock_guard<std::mutex> lock(bookingLock);
        int seat = findSeat(seats, from, to, selected);
        if (seat < 0) return {0, 0};

        int id = saveTicket(passenger, seat, from, to);
        for (int k = from; k < to; ++k) {
            seats[seat].occupied[k] = id;
        }
        return {id, seat + 1};
    }

    // 验票时间采用模拟列车当日的时刻，允许到站时上车，发车时停止。
    std::string checkIn(int id, int passengerId, const std::string& station, int time) {
        std::lock_guard<std::mutex> lock(bookingLock);
        if (id <= 0 || id > static_cast<int>(tickets.size())) return "车票不存在";
        Ticket& ticket = tickets[id - 1];
        const Stop& stop = stops[ticket.from];
        if (ticket.passengerId != passengerId) return "乘客与车票不符";
        if (ticket.boardedAt >= 0) return "车票已使用";
        if (station != stop.name) return "上车站不符";
        if (time < stop.arrival) return "列车尚未到站";
        if (time >= ticket.departure) return "列车已发车";
        if (seats[ticket.seat].occupied[ticket.from] != id) return "座位与车票不符";
        for (const Ticket& other : tickets)
            if (other.seat == ticket.seat && isOnboard(other, time)) return "座位已有乘客";
        ticket.boardedAt = time;
        return "";
    }

    bool board(int ticketNumber, const Passenger& passenger,
               const std::string& station, int time) {
        return checkIn(ticketNumber, passenger.id, station, time).empty();
    }

    // 返回快照，让终端在锁外显示。座位号从 1 开始。
    std::vector<Ticket> records(int seatNumber = 0) const {
        std::lock_guard<std::mutex> lock(bookingLock);
        if (seatNumber == 0) return tickets;
        std::vector<Ticket> result;
        if (seatNumber < 1 || seatNumber > capacity()) return result;
        // 同一张全程票连续占用多个区段，只显示一次。
        for (int id : seats[seatNumber - 1].occupied)
            if (id && (result.empty() || result.back().number != id))
                result.push_back(tickets.at(id - 1));
        return result;
    }

    int capacity() const { return static_cast<int>(seats.size()); }

    static bool isOnboard(const Ticket& ticket, int time) {
        return ticket.boardedAt >= 0 && ticket.boardedAt <= time && time < ticket.arrival;
    }

    std::string positionAt(int time) const {
        if (time < stops.front().arrival) return "未到始发站";
        for (const auto& edge : edges) {
            const Stop& from = stops[edge.first];
            const Stop& to = stops[edge.second];
            if (time < from.departure) return from.name;
            if (time < to.arrival) return from.name + " → " + to.name;
        }
        return "已到终点 " + stops.back().name;
    }

    void showAt(int time) const {
        std::lock_guard<std::mutex> lock(bookingLock);
        std::cout << std::setfill('0') << std::setw(2) << time / 60 << ':'
                  << std::setw(2) << time % 60 << "  " << number << "  "
                  << positionAt(time) << "  车上乘客";
        bool found = false;
        for (const Ticket& ticket : tickets) {
            if (isOnboard(ticket, time)) {
                std::cout << "  " << ticket.passengerName << "/座位 " << ticket.seat + 1;
                found = true;
            }
        }
        if (!found) std::cout << "（空）";
        std::cout << '\n';
    }

private:
    // 调用时已持有本车的锁。再锁定该乘客的列表，始终按车次、乘客的顺序加锁。
    int saveTicket(Passenger& passenger, int seat, int from, int to) {
        int id = static_cast<int>(tickets.size()) + 1;
        tickets.push_back({id, number, passenger.id, passenger.name, seat, from, to,
                           stops[from].departure, stops[to].arrival});
        try {
            std::lock_guard<std::mutex> guard(passenger.ticketLock);
            passenger.tickets.push_back({number, id});
        } catch (...) {
            // 乘客列表写入失败时，撤销本次车票记录，座位尚未写入。
            tickets.pop_back();
            throw;
        }
        return id;
    }

    std::string number;
    std::vector<Stop> stops;
    std::vector<std::pair<int, int>> edges;
    std::vector<Seat> seats;
    std::vector<Ticket> tickets;
    mutable std::mutex bookingLock;  // 每趟列车独立管理座位和车票。
};

inline void require(bool ok, const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Trip {
    int from;
    int to;
};

// 抢最后一张票时，先按顺序预售其余全程票，再启动测试计时。
inline int prepareLastSeat(Train& train) {
    Passenger passenger;
    passenger.name = "已购票乘客";
    for (int i = 1; i < testSeats; ++i) {
        passenger.id = -i;
        Booking ticket = train.sell(passenger, 0, 2);
        require(ticket.seatNumber == i, "预售座位失败");
    }
    return testSeats - 1;
}

// 两种模式只在开抢前同步一次。每个工作线程按自己的进度处理一段请求。
template<class Process>
double runWorkers(int threads, int count, Process process) {
    std::atomic<int> ready{0};
    std::vector<std::future<void>> workers;
    workers.reserve(threads);
    std::promise<void> signal;
    auto start = signal.get_future().share();
    for (int t = 0; t < threads; ++t) {
        workers.push_back(std::async(std::launch::async, [&, t, start] {
            int first = t * count / threads;
            int last = (t + 1) * count / threads;
            ++ready;
            start.get();
            for (int i = first; i < last; ++i) {
                process(i);
            }
        }));
    }
    // 全部线程就绪后统一开始，计时不含生成数据和核对结果。
    while (ready.load() < threads) std::this_thread::yield();
    auto begin = std::chrono::steady_clock::now();
    signal.set_value();
    for (auto& worker : workers) worker.get();
    auto end = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(end - begin).count();
}

// 一个请求对应一名乘客和一个返回结果。各线程只写自己分到的部分。
inline double runRequests(Train& train, int threads, const std::vector<Trip>& trips,
                   std::vector<Booking>& replies) {
    int count = static_cast<int>(trips.size());
    std::vector<Passenger> passengers(count);
    for (int i = 0; i < count; ++i) {
        passengers[i].id = i + 1;
        passengers[i].name = "测试乘客";
    }
    return runWorkers(threads, count, [&](int i) {
        replies[i] = train.sell(passengers[i], trips[i].from, trips[i].to);
    });
}

struct Counts {
    int sold = 0;
    int oversold = 0;
    int used[2] = {0, 0};
    int reused = 0;
    // 用户编号从 1 开始。0 表示没有与该用户关联的另一张票。
    std::vector<int> conflictWith;
    std::vector<int> sharedWith;
};

// 对两段测试线路，独立按每次请求的区段、返回的座位号逐项核对。
inline Counts checkSales(int seats, const std::vector<Trip>& trips,
                  const std::vector<Booking>& replies, int presold = 0) {
    Counts result;
    require(trips.size() == replies.size(), "请求与返回结果数量不符");
    result.conflictWith.resize(replies.size());
    result.sharedWith.resize(replies.size());
    std::vector<int> first(seats, 0), second(seats, 0);
    require(presold >= 0 && presold < seats, "预售数量无效");
    std::vector<bool> issued(presold + trips.size() + 1, false);
    for (size_t i = 0; i < replies.size(); ++i) {
        require(trips[i].from >= 0 && trips[i].from < trips[i].to &&
                trips[i].to <= 2, "请求的区段无效");
        int id = replies[i].ticketNumber;
        int seat = replies[i].seatNumber - 1;
        require(id >= 0 && id < static_cast<int>(issued.size()), "票号无效或请求未完成");
        if (id == 0) {
            require(seat == -1, "无票时座位号应为 0");
            continue;
        }
        require(seat >= presold && seat < seats && id > presold && !issued[id],
                "座位已预售、座位号无效或票号重复");
        issued[id] = true;
        ++result.sold;
        bool conflict = false;
        for (int k = trips[i].from; k < trips[i].to; ++k) {
            int& entry = (k == 0 ? first[seat] : second[seat]);
            if (entry != 0) {
                conflict = true;
                result.conflictWith[i] = entry;
                result.conflictWith[entry - 1] = static_cast<int>(i) + 1;
            } else {
                entry = static_cast<int>(i) + 1;
                ++result.used[k];
            }
        }
        if (conflict) ++result.oversold;  // 一张票即使两段都冲突也只计一次。
    }
    for (int i = 0; i < seats; ++i) {
        if (first[i] && second[i] && first[i] != second[i] &&
            !result.conflictWith[first[i] - 1] && !result.conflictWith[second[i] - 1]) {
            ++result.reused;
            result.sharedWith[first[i] - 1] = second[i];
            result.sharedWith[second[i] - 1] = first[i];
        }
    }
    return result;
}

const vector<Stop> route1 = {{"合肥南", 530, 540}, {"巢湖东", 560, 565}, {"芜湖", 585, 585}};
const vector<Stop> route2 = {{"合肥南", 550, 560}, {"巢湖东", 580, 584}, {"芜湖", 605, 605}};

// 二、验票示例与命令行测试

void checkBoarding(Train& train, int ticket, const Passenger& who,
                   const std::string& station, int time, bool expected) {
    bool allowed = train.board(ticket, who, station, time);
    std::cout << "票号 " << ticket << "  " << who.name << "  " << station << "  "
              << std::setfill('0') << std::setw(2) << time / 60 << ':'
              << std::setw(2) << time % 60 << "  " << (allowed ? "通过" : "拒绝") << '\n';
    require(allowed == expected, "验票结果与预期不符");
}

void demo() {
    Train first("G01", route1, 1);
    Train second("G02", route2, 2);
    Passenger a{101, "甲", "示例身份01", "示例电话01", {}, {}};
    Passenger b{102, "乙", "示例身份02", "示例电话02", {}, {}};
    Passenger c{103, "丙", "示例身份03", "示例电话03", {}, {}};
    first.showRoute();
    second.showRoute();
    Booking firstPart = first.sell(a, 0, 1);
    Booking lastPart = first.sell(b, 1, 2);
    require(firstPart.seatNumber == 1 && lastPart.seatNumber == 1, "分段售票失败");
    require(first.sell(c, 0, 2).ticketNumber == 0, "全程票与已售区段冲突");
    std::cout << "G01  甲、乙分段使用 1 号座，丙申请全程票：无票\n";
    std::cout << "G01  验票结果\n";
    checkBoarding(first, firstPart.ticketNumber, b, "合肥南", 536, false);
    checkBoarding(first, lastPart.ticketNumber, b, "合肥南", 536, false);
    checkBoarding(first, firstPart.ticketNumber, a, "合肥南", 540, false);
    checkBoarding(first, firstPart.ticketNumber, a, "合肥南", 536, true);
    checkBoarding(first, firstPart.ticketNumber, a, "合肥南", 537, false);
    first.showAt(550);
    second.showAt(550);
    Booking wholeTrip = second.sell(c, 0, 2);
    require(wholeTrip.seatNumber == 1, "G02 全程票分配失败");
    require(second.board(wholeTrip.ticketNumber, c, "合肥南", 554), "丙验票失败");
    require(first.board(lastPart.ticketNumber, b, "巢湖东", 562), "乙验票失败");
    first.showAt(562);
    second.showAt(562);
}

void benchmark() {
    const int seats = testSeats;
    const int requests = testPassengers;
    const int repeats = 5;
    std::vector<Trip> trips(requests, {0, 2});
    // 逐轮数据可用 > rounds.csv 保存，终端仍显示各组汇总。
    std::cout << "threads,round,requests,sold,sold_out,oversold,seconds,requests_per_second\n";
    std::cerr << "Full route: " << seats << " seats, " << requests << " requests per round\n";
    std::cerr << "threads   rounds    sold    oversold    mean requests/s\n";
    for (int threads : {1, 2, 4, 8}) {
        double totalRate = 0;
        int totalSold = 0, totalConflicts = 0;
        for (int round = 1; round <= repeats; ++round) {
            Train train("G01", route1, seats);
            std::vector<Booking> replies(requests, {-1, 0});
            double seconds = runRequests(train, threads, trips, replies);
            Counts count = checkSales(seats, trips, replies);
            std::cout << threads << ',' << round << ',' << requests << ','
                      << count.sold << ',' << requests - count.sold << ',' << count.oversold
                      << ',' << std::setprecision(12) << seconds << ',' << requests / seconds << '\n';
            require(count.sold == seats && count.oversold == 0, "全程售票核验失败");
            totalRate += requests / seconds;
            totalSold += count.sold;
            totalConflicts += count.oversold;
        }
        std::cerr << std::setw(7) << threads << std::setw(9) << repeats
                  << std::setw(8) << totalSold << std::setw(12) << totalConflicts
                  << std::setw(19) << std::fixed << std::setprecision(1)
                  << totalRate / repeats << '\n';
    }
}

void segmentTest() {
    const int seats = testSeats;
    const int requests = testPassengers;
    Train train("G01", route1, seats);
    std::vector<Trip> choices = {{0, 1}, {1, 2}, {0, 2}};
    std::mt19937 generator(48);
    std::uniform_int_distribution<int> pick(0, 2);
    std::vector<Trip> trips(requests);
    for (Trip& trip : trips) trip = choices[pick(generator)];
    std::vector<Booking> replies(requests, {-1, 0});
    runRequests(train, 8, trips, replies);
    Counts count = checkSales(seats, trips, replies);
    std::cout << "Mixed routes: 8 threads, " << requests << " requests, seed 48\n"
              << "sold=" << count.sold << "  reused=" << count.reused
              << "  oversold=" << count.oversold << '\n'
              << "occupied: A-B=" << count.used[0] << "  B-C=" << count.used[1] << '\n';
    require(count.oversold == 0 && count.reused > 0, "分段售票核验失败");
}

// 三、终端输入与显示设置

// 两个平台都把按键转换成菜单使用的同一组键值。
enum Key { Up = 256, Down, Left, Right, EscapeKey, PgUp, PgDown, Quit, Ignore };

#ifdef _WIN32
// Windows 控制台：使用 UTF-8 输出中文，启用颜色与清屏。
struct Terminal {
    HANDLE output = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD outputMode = 0, inputMode = 0;
    UINT codePage = GetConsoleOutputCP();
    bool hasOutput = GetConsoleMode(output, &outputMode) != 0;
    bool hasInput = GetConsoleMode(input, &inputMode) != 0;
    bool active = false;

    explicit Terminal(bool interactive) {
        if (codePage) SetConsoleOutputCP(CP_UTF8);
        if (!interactive) return;
        if (hasInput)
            SetConsoleMode(input, inputMode & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT));
        if (hasOutput)
            active = SetConsoleMode(output, outputMode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
        if (active) cout << "\033[?1049h" << flush;
    }

    ~Terminal() {
        if (active) cout << "\033[0m\033[?25h\033[?1049l";
        cout.flush();
        if (hasInput) SetConsoleMode(input, inputMode);
        if (hasOutput) SetConsoleMode(output, outputMode);
        if (codePage) SetConsoleOutputCP(codePage);
    }
};

int readKey() {
    DWORD mode;
    bool console = GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) != 0;
    int key = console ? _getwch() : cin.get();
    if (key == EOF || key == 0xffff || key == 3 || key == 4 || key == 26) return Quit;
    if (key == '\r') return '\n';
    if (key == 27) return EscapeKey;
    if (console && (key == 0 || key == 224)) {
        switch (_getwch()) {
            case 72: return Up;
            case 80: return Down;
            case 75: return Left;
            case 77: return Right;
            case 73: return PgUp;
            case 81: return PgDown;
            default: return Ignore;
        }
    }
    return key < 128 ? key : Ignore;
}

int terminalRows() {
    CONSOLE_SCREEN_BUFFER_INFO info{};
    if (!GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &info)) return 24;
    return info.srWindow.Bottom - info.srWindow.Top + 1;
}

#else
volatile sig_atomic_t interrupted = 0;

// 关闭行缓冲和按键回显，方向键无需回车。退出时恢复原来的终端设置。
struct Terminal {
    termios saved{};
    bool active = false;

    explicit Terminal(bool interactive) {
        if (!interactive || !isatty(STDOUT_FILENO) || tcgetattr(STDIN_FILENO, &saved) != 0) return;
        termios settings = saved;
        settings.c_lflag &= ~(ICANON | ECHO | ISIG | IEXTEN);
        settings.c_iflag &= ~IXON;
        settings.c_cc[VMIN] = 1;
        settings.c_cc[VTIME] = 0;
        struct sigaction stop{};
        stop.sa_handler = [](int) { interrupted = 1; };
        for (int sig : {SIGINT, SIGTERM, SIGHUP}) sigaction(sig, &stop, nullptr);
        active = tcsetattr(STDIN_FILENO, TCSANOW, &settings) == 0;
        if (active) cout << "\033[?1049h";
    }

    ~Terminal() {
        if (active) {
            tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved);
            cout << "\033[0m\033[?25h\033[?1049l" << flush;
        }
    }
};

int nextByte(int timeout) {
    pollfd input{STDIN_FILENO, POLLIN, 0};
    if (interrupted) return Quit;
    int state = poll(&input, 1, timeout);
    if (state == 0) return EscapeKey;
    unsigned char c;
    if (state < 0 || read(STDIN_FILENO, &c, 1) != 1 || c == 3 || c == 4) return Quit;
    return c;
}

int readKey() {
    int key = nextByte(-1);
    if (key == '\r') return '\n';
    if (key != 27) return key;
    int prefix = nextByte(60);
    if (prefix == EscapeKey || prefix == Quit) return prefix;
    if (prefix != '[' && prefix != 'O') return EscapeKey;
    string digits;
    for (int i = 0; i < 16; ++i) {
        int c = nextByte(60);
        if (c == Quit || c == EscapeKey) return c;
        if (c == 'A') return Up;
        if (c == 'B') return Down;
        if (c == 'C') return Right;
        if (c == 'D') return Left;
        if (c == '~' && digits == "5") return PgUp;
        if (c == '~' && digits == "6") return PgDown;
        if (c >= 64 && c <= 126) return Ignore;
        digits += char(c);
    }
    return Ignore;
}

int terminalRows() {
    winsize size{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 && size.ws_row) return size.ws_row;
    return 24;
}

#endif

// 四、乘客购票、并发对照与菜单操作

string clockText(int minutes) {
    ostringstream text;
    text << setfill('0') << setw(2) << minutes / 60 << ':' << setw(2) << minutes % 60;
    return text.str();
}

string tripText(const Trip& trip) {
    return route1[trip.from].name + " -> " + route1[trip.to].name;
}

struct Counter {
    Train first{"G01", route1, 1};
    Train second{"G02", route2, 2};
    vector<string> history;
    vector<unique_ptr<Passenger>> passengers;
    int train = 1;
    Trip trip{0, 1};

    Train& selectedTrain() { return train == 1 ? first : second; }

    string journey() const {
        const auto& route = train == 1 ? route1 : route2;
        string name = train == 1 ? "G01" : "G02";
        return name + "   " + tripText(trip) + "   " + clockText(route[trip.from].departure)
             + " - " + clockText(route[trip.to].arrival);
    }

    string purchase() {
        auto person = make_unique<Passenger>();
        Passenger& passenger = *person;
        passenger.id = int(history.size()) + 1;
        passenger.identity = "ID-" + to_string(passenger.id);
        passenger.phone = "TEL-" + to_string(passenger.id);
        passenger.name = "乘客" + to_string(passenger.id);
        // 票面座位由 sell 在锁内自动分配。
        Booking ticket = selectedTrain().sell(passenger, trip.from, trip.to);
        if (!ticket.ticketNumber) return journey() + "   无票";
        passengers.push_back(std::move(person));
        history.push_back(passenger.name + "   " + journey() + "   " +
                          to_string(ticket.seatNumber) + " 号座   票号 " + to_string(ticket.ticketNumber));
        return "购票成功   " + to_string(ticket.seatNumber) + " 号座";
    }
};

// 单个区段的读写是原子操作，但从查找空座到写入票号之间没有互斥保护。
struct TestSeat {
    array<atomic<int>, 2> occupied;
};

double runWithoutLock(const vector<Seat>& initial, int threads, int presold,
                      const vector<Trip>& trips, vector<Booking>& replies) {
    vector<TestSeat> seats(initial.size());
    for (size_t i = 0; i < seats.size(); ++i) {
        for (int k = 0; k < 2; ++k) {
            seats[i].occupied[k].store(initial[i].occupied[k]);
        }
    }
    // 票号独立递增。每个线程只写自己的结果，避免并发修改共享车票列表。
    atomic<int> nextTicket{presold + 1};
    return runWorkers(threads, static_cast<int>(trips.size()), [&](int i) {
        const Trip& trip = trips[i];
        int seat = findSeat(seats, trip.from, trip.to);
        if (seat < 0) {
            replies[i] = {0, 0};
            return;
        }
        int id = nextTicket.fetch_add(1);
        for (int k = trip.from; k < trip.to; ++k) {
            seats[seat].occupied[k].store(id);
        }
        replies[i] = {id, seat + 1};
    });
}

struct Race {
    int mode;
    bool useLock;
    int people, threads, seats;
    vector<Trip> trips;
    vector<Booking> replies;
    Counts counts;
    double milliseconds = 0;
    int winner = 0;
    int presold = 0;

    Race(int scenario, int n, int workers, bool protect = true)
        : mode(scenario), useLock(protect), people(n), threads(workers), seats(testSeats),
          trips(n, {0, 2}), replies(n, {-1, 0}) {
        if (mode == 2) {
            Trip choices[] = {{0, 1}, {1, 2}, {0, 2}};
            mt19937 generator(48);
            uniform_int_distribution<int> pick(0, 2);
            for (Trip& trip : trips) trip = choices[pick(generator)];
        }
        Train train("G01", route1, seats);
        if (mode == 1) presold = prepareLastSeat(train);
        if (useLock) {
            milliseconds = runRequests(train, threads, trips, replies) * 1000;
        } else {
            milliseconds = runWithoutLock(train.copySeats(), threads, presold, trips, replies) * 1000;
        }
        counts = checkSales(seats, trips, replies, presold);
        if (presold && counts.sold == 1) {
            for (int i = 0; i < people; ++i)
                if (replies[i].ticketNumber > 0) winner = i + 1;
        }
    }

    void printRow(int i) const {
        const Booking& ticket = replies[i];
        cout << "用户" << left << setw(7) << i + 1 << tripText(trips[i]);
        if (trips[i].to == 2) cout << "  ";
        if (ticket.ticketNumber == 0) {
            cout << "    无票    -       -       -\n";
            return;
        }
        cout << (counts.conflictWith[i] ? "    冲突    " : "    成功    ")
             << setw(8) << ticket.ticketNumber << setw(8) << ticket.seatNumber;
        if (counts.conflictWith[i])
            cout << "与用户" << counts.conflictWith[i] << " 重叠";
        else if (counts.sharedWith[i])
            cout << "与用户" << counts.sharedWith[i] << " 分段共用";
        else
            cout << "无重复";
        cout << '\n';
    }

    vector<int> selectRows(int kind, int number) const {
        vector<int> rows;
        for (int i = 0; i < people; ++i) {
            if (kind == 3 && i + 1 != number) continue;
            if (kind == 4 && replies[i].seatNumber != number) continue;
            if (kind == 5 && !replies[i].ticketNumber) continue;
            if (kind == 6 && !counts.sharedWith[i]) continue;
            if (kind == 7 && !counts.conflictWith[i]) continue;
            rows.push_back(i);
        }
        return rows;
    }
};

enum Page { Home, Boarding, State, Lookup, Buy, Origin, Destination, Confirm, Reset, Test, People, Threads, Results, UserQuery, SeatQuery };
using Option = pair<int, string>;

struct Command {
    string name;
    string label;
};

const vector<Command> commands = {
    {"buy","乘客购票"}, {"board","乘客验票"}, {"state","列车状态查询"},
    {"lookup","座位乘客查询"}, {"test","并发抢票"}, {"sample","载入示例"}, {"last","抢最后一张票"},
    {"mix","随机区间"}, {"full","全程抢票"}, {"lock","切换抢票锁"}, {"set","人数与线程数"},
    {"reset","重置购票"}, {"home","主菜单"}, {"quit","退出"}
};
const vector<Command> resultCommands = {
    {"user","查询用户"}, {"seat","查询座位"}, {"won","购票成功"},
    {"shared","分段共用"}, {"conflict","重复售票"}, {"all","全部订单"}
};

int numberOf(const string& text) {
    if (text.empty() || text.size() > 6 || text.find_first_not_of("0123456789") != string::npos)
        return -1;
    return stoi(text);
}

struct App {
    Page page = Home;
    unique_ptr<Counter> counter = make_unique<Counter>();
    unique_ptr<Race> race;
    int people = testPassengers, threads = 8, pendingPeople = testPassengers;
    vector<int> rows;
    int cursor = 0;
    int pageSize = 8;
    string input, message;
    bool quit = false;
    bool useLock = true;
    bool search = false;
    int commandIndex = 0;

    // 手动购票与三项查询共用 Counter。抢票实验单独新建列车。
    vector<string> fields;
    bool replacing = true;
    int minute = 550;

    void go(Page next, string notice = "") {
        page = next;
        message = notice;
        input.clear();
        cursor = 0;
        search = false;
    }

    void back() {
        switch (page) {
            case Home: quit = true; break;
            case Origin: case Destination: case Confirm: case Reset: go(Buy); break;
            case People: case Threads: case Results: go(Test); break;
            case UserQuery: case SeatQuery: go(Results); break;
            default: go(Home);
        }
    }

    vector<Option> choices() const {
        switch (page) {
            case Home: return {{1,"乘客购票"}, {2,"乘客验票"}, {3,"列车状态查询"},
                               {4,"座位乘客查询"}, {5,"并发抢票测试"}, {0,"退出"}};
            case Buy: return {{1,"G01    09:00 - 09:45    共 1 个座位"},
                              {2,"G02    09:20 - 10:05    共 2 个座位"},
                              {3,"重置购票记录"}, {0,"返回"}};
            case Origin: return {{1,"合肥南"}, {2,"巢湖东"}, {0,"返回"}};
            case Destination:
                if (counter->trip.from == 0) return {{2,"巢湖东"}, {3,"芜湖"}, {0,"返回"}};
                return {{3,"芜湖"}, {0,"返回"}};
            case Confirm: return {{1,"确认购票（自动分配座位）"}, {0,"取消"}};
            case Reset: return {{0,"取消"}, {1,"确认清空购票记录"}};
            case Test: return {{1,"抢最后一张票   余票 1 张"}, {2,"随机区间     共 " + to_string(testSeats) + " 个座位"},
                               {3,"全程抢票     共 " + to_string(testSeats) + " 个座位"},
                               {4,"人数与线程数"}, {0,"返回"}};
            default: return {};
        }
    }

    // 设置页既可直接输入，也可用方向键在常用值之间切换。
    vector<int> presets() const {
        if (page == People) return {100, 500, 1000, 5000, 8000, 10000};
        vector<int> values;
        for (int n : {1, 2, 4, 8, 16, 32})
            if (n <= pendingPeople) values.push_back(n);
        return values;
    }

    void run(int mode) {
        race = make_unique<Race>(mode, people, threads, useLock);
        filter(8);
    }

    void toggleLock() {
        if (page == Results) {
            // 在结果页按 L，沿用上轮场景、人数和线程数，重新从相同余票开始。
            useLock = !race->useLock;
            race = make_unique<Race>(race->mode, race->people, race->threads, useLock);
            filter(8);
        } else {
            useLock = !useLock;
            go(Test);
        }
    }

    void filter(int kind, int value = 0) {
        rows = race->selectRows(kind, value);
        go(Results);
    }

    bool inForm() const { return page == Boarding || page == State || page == Lookup; }

    Train& formTrain() { return fields[0] == "2" ? counter->second : counter->first; }

    void openForm(Page next) {
        go(next);
        replacing = true;
        string train = to_string(counter->train);
        if (page == State) fields = {clockText(minute)};
        if (page == Lookup) fields = {train, "1", clockText(minute)};
        if (page != Boarding) { submitForm(); return; }
        fields = {train, "1", "1", "1", clockText(minute)};
        for (const Ticket& t : formTrain().records()) {
            if (t.boardedAt >= 0) continue;
            fields = {train, to_string(t.number), to_string(t.passengerId),
                      to_string(t.from + 1), clockText(t.from == 0 ? t.departure - 4 : t.departure - 3)};
            break;
        }
    }

    // 仅在空白会话下加载，使用与手动操作相同的售票与验票流程。
    void sample() {
        if (!counter->history.empty()) {
            go(Buy, "已有车票。载入示例前请先重置购票记录。");
            return;
        }
        auto& c = *counter;
        c.train = 1;
        c.trip = {0,1}; c.purchase();
        c.trip = {1,2}; c.purchase();
        c.train = 2;
        c.trip = {0,2}; c.purchase();
        require(c.first.board(1, *c.passengers[0], "合肥南", 536), "示例验票失败");
        require(c.first.board(2, *c.passengers[1], "巢湖东", 562), "示例验票失败");
        require(c.second.board(1, *c.passengers[2], "合肥南", 554), "示例验票失败");
        c.train = 1;
        minute = 550;
        openForm(State);
    }

    static int parseTime(string s) {
        if (s.size() == 5 && s[2] == ':') s.erase(2,1);
        if (s.size() != 4 || numberOf(s) < 0) return -1;
        int h = numberOf(s.substr(0,2)), m = numberOf(s.substr(2));
        return h < 24 && m < 60 ? h * 60 + m : -1;
    }

    void formKey(int key) {
        if (key == Up || key == Down || key == '\t') {
            int n = static_cast<int>(fields.size());
            cursor = (cursor + n + (key == Up ? -1 : 1)) % n;
            replacing = true;
            return;
        }
        if (key == '\n') { submitForm(); replacing = true; return; }
        string& s = fields[cursor];
        bool clock = cursor + 1 == static_cast<int>(fields.size());
        message.clear();
        if (key == Left || key == Right) {
            int delta = key == Right ? 1 : -1;
            if (clock) s = clockText((max(0,parseTime(s)) + delta + 1440) % 1440);
            else {
                int high = cursor == 0 ? 2 : page == Lookup ? formTrain().capacity()
                    : cursor == 1 ? int(formTrain().records().size())
                    : cursor == 2 ? int(counter->passengers.size()) : 3;
                s = to_string(clamp(numberOf(s) + delta, 1, max(1,high)));
            }
            replacing = true;
        } else if (key == 127 || key == 8) {
            if (!s.empty()) s.pop_back();
            replacing = false;
        } else if ((key >= '0' && key <= '9') || (clock && key == ':')) {
            if (replacing) s.clear();
            if (s.size() < 6) s += char(key);
            replacing = false;
        }
    }

    string trainState(Train& train, const string& name, int time) {
        string out = name + "   " + train.positionAt(time);
        int count = 0;
        for (const Ticket& t : train.records()) {
            if (!Train::isOnboard(t,time)) continue;
            out += "   " + t.passengerName + "/" + to_string(t.seat+1) + "号座";
            ++count;
        }
        return out + "   在车 " + to_string(count) + "/" + to_string(train.capacity());
    }

    string seatState(Train& train, int seat, int time) {
        if (seat < 1 || seat > train.capacity()) return "座位号无效";
        string occupant = "当前无人", bookings;
        for (const Ticket& t : train.records(seat)) {
            bool aboard = Train::isOnboard(t,time);
            if (aboard) occupant = "在座 " + t.passengerName;
            string state = aboard ? "在车" : time >= t.arrival ? "行程已结束" :
                time >= t.departure ? "未乘车" : "尚未上车";
            bookings += "\n票号 " + to_string(t.number) + "   " + t.passengerName + "   "
                + tripText({t.from,t.to}) + "   " + clockText(t.departure) + "-"
                + clockText(t.arrival) + "   " + state;
        }
        return to_string(seat) + " 号座   " + occupant
            + (bookings.empty() ? "\n尚未售票" : bookings);
    }

    void submitForm() {
        int time = parseTime(fields.back());
        if (time < 0) { message = "时间应为 00:00 至 23:59"; return; }
        fields.back() = clockText(time);
        if (page == State) {
            minute = time;
            message = clockText(time) + "\n" + trainState(counter->first,"G01",time)
                + "\n" + trainState(counter->second,"G02",time);
            return;
        }
        if (fields[0] != "1" && fields[0] != "2") { message="请选择车次 1 或 2"; return; }
        auto& train = formTrain();
        string label = "G0" + fields[0] + "   " + clockText(time) + "   ";
        if (page == Lookup) {
            minute = time;
            message = label + seatState(train, numberOf(fields[1]), time);
            return;
        }
        int stop = numberOf(fields[3]);
        if (stop < 1 || stop > 3) { message = "车站编号无效"; return; }
        string error = train.checkIn(numberOf(fields[1]), numberOf(fields[2]),
                                     route1[stop-1].name, time);
        message = error.empty() ? label + "验票通过   乘客" + fields[2] + " 已上车"
                                : "拒绝上车   " + error;
        if (error.empty()) { minute = time; counter->train = numberOf(fields[0]); }
    }

    void drawForm() {
        vector<string> labels;
        if (page == Boarding) labels = {"车次","票号","乘客编号","上车站","时间"};
        if (page == Lookup) labels = {"车次","座位号","时间"};
        if (page == State) labels = {"时间"};
        cout << (page == Boarding ? "乘客验票" : page == Lookup ? "座位乘客查询" : "列车状态查询")
             << "\n\n         [1] 合肥南     [2] 巢湖东     [3] 芜湖\n"
             << "[1] G01  08:50-09:00    09:20-09:25    09:45\n"
             << "[2] G02  09:10-09:20    09:40-09:44    10:05\n\n";
        for (int i = 0; i < int(fields.size()); ++i)
            cout << (i == cursor ? "\033[1;36m> " : "  ") << labels[i] << "   " << fields[i] << "\033[0m\n";
        if (!message.empty()) cout << "\n" << message << '\n';
        if (page == Boarding) {
            if (counter->history.empty()) cout << "\n请先购票  /buy\n";
            else if (fields[0]=="1" || fields[0]=="2") {
                for (const auto& t : formTrain().records())
                    cout << "\nG0" << fields[0] << "  票号 " << t.number << "  " << t.passengerName
                         << "  " << tripText({t.from,t.to}) << "  " << t.seat+1 << "号座"
                         << (t.boardedAt >= 0 ? "  已验" : "  未验");
                cout << '\n';
            }
        }
        cout << "\n↑↓ 选项  ←→ 调整  输入数字（时间如 0922）  回车确认  Esc 返回";
    }


    void choose(int n) {
        if (n == 0) { back(); return; }
        switch (page) {
            case Home:
                if (n == 1 || n == 5) go(n == 1 ? Buy : Test);
                else openForm(n == 2 ? Boarding : n == 3 ? State : Lookup);
                break;
            case Buy:
                if (n == 3) go(Reset);
                else { counter->train = n; go(Origin); }
                break;
            case Origin:
                counter->trip.from = n - 1;
                go(Destination);
                break;
            case Destination:
                counter->trip.to = n - 1;
                if (counter->selectedTrain().availableSeats(counter->trip.from, n-1).empty())
                    go(Buy, counter->journey() + "   无票");
                else go(Confirm);
                break;
            case Confirm: go(Buy, counter->purchase()); break;
            case Reset:
                counter = make_unique<Counter>();
                go(Buy, "已重置");
                break;
            case Test:
                if (n == 4) go(People);
                else run(n);
                break;
            case People:
                pendingPeople = n;
                go(Threads);
                break;
            case Threads:
                people = pendingPeople;
                threads = n;
                go(Test);
                break;
            case UserQuery: filter(3, n); break;
            case SeatQuery: filter(4, n); break;
            default: break;
        }
    }

    void enterNumber(int n) {
        int low = page == People ? 2 : 1;
        int high = testPassengers;
        if (page == Threads) high = min(pendingPeople, 32);
        if (page == UserQuery) high = race->people;
        if (page == SeatQuery) high = race->seats;
        if (n >= low && n <= high) choose(n);
        else message = "范围 " + to_string(low) + " - " + to_string(high);
        input.clear();
    }

    vector<Command> matching() const {
        vector<Command> matches;
        string prefix = input.substr(0, input.find(' '));
        auto append = [&](const vector<Command>& list) {
            for (const auto& cmd : list)
                if (cmd.name.find(prefix) == 0) matches.push_back(cmd);
        };
        if (race) append(resultCommands);
        append(commands);
        return matches;
    }

    void executeCommand() {
        auto matches = matching();
        if (matches.empty()) return;
        string cmd = matches[commandIndex].name;
        size_t space = input.find(' ');
        string arg = space == string::npos ? "" : input.substr(space + 1);
        if (!arg.empty() && cmd != "user" && cmd != "seat") {
            message = "该命令无需参数";
            return;
        }
        if (cmd == "board") openForm(Boarding);
        if (cmd == "state") openForm(State);
        if (cmd == "lookup") openForm(Lookup);
        if (cmd == "sample") sample();
        if (cmd == "home") go(Home);
        if (cmd == "buy") go(Buy);
        if (cmd == "test") go(Test);
        if (cmd == "lock") toggleLock();
        if (cmd == "set") go(People);
        if (cmd == "reset") go(Reset);
        if (cmd == "quit") quit = true;
        if (cmd == "last") run(1);
        if (cmd == "mix") run(2);
        if (cmd == "full") run(3);
        if (cmd == "won") filter(5);
        if (cmd == "shared") filter(6);
        if (cmd == "conflict") filter(7);
        if (cmd == "all") filter(8);
        if (cmd == "user" || cmd == "seat") {
            go(cmd == "user" ? UserQuery : SeatQuery);
            if (!arg.empty()) enterNumber(numberOf(arg));
        }
    }

    void commandKey(int key) {
        auto matches = matching();
        if (key == EscapeKey) { search = false; input.clear(); return; }
        if (key == '\n') { executeCommand(); return; }
        if ((key == Up || key == Down) && !matches.empty()) {
            int n = int(matches.size());
            commandIndex = (commandIndex + n + (key == Up ? -1 : 1)) % n;
            return;
        }
        if (key == 127 || key == 8) {
            if (input.empty()) search = false;
            else input.pop_back();
        } else if ((key == '\t' || key == Right) && !matches.empty()) {
            input = matches[commandIndex].name;
        } else if (key >= 32 && key < 127 && input.size() < 32) {
            input += char(key);
        }
        commandIndex = 0;
    }

    void resultKey(int key) {
        int last = max(0, int(rows.size()) - 1);
        if (key == Left || key == PgUp || key == '2') cursor = max(0, cursor - pageSize);
        if (key == Right || key == PgDown || key == '1') cursor = min(last, cursor + pageSize);
        if (key == Up) cursor = max(0, cursor - 1);
        if (key == Down) cursor = min(last, cursor + 1);
        if (key == '3') go(UserQuery);
        if (key == '4') go(SeatQuery);
        if (key >= '5' && key <= '8') filter(key - '0');
        if (key == '0') go(Test);
        if (key == '\n' && !rows.empty()) {
            int seat = race->replies[rows[cursor]].seatNumber;
            if (seat > 0) filter(4, seat);
            else message = "该用户未购得车票";
        }
    }

    void handle(int key) {
        if (key == Quit) { quit = true; return; }
        if (key == Ignore) return;
        if (search) { message.clear(); commandKey(key); return; }
        if ((key == 'l' || key == 'L') && (page == Test || page == Results)) {
            toggleLock();
            return;
        }
        if (key == '/') {
            search = true;
            input.clear();
            message.clear();
            commandIndex = 0;
            return;
        }
        if (key == 'q') { quit = true; return; }
        if (key == EscapeKey) { back(); return; }
        if (inForm()) { formKey(key); return; }
        if (key == 127 || key == 8) {
            if (!input.empty()) input.pop_back();
            return;
        }
        if (page == Results && input.empty() && (key < '0' || key > '9')) {
            message.clear();
            resultKey(key);
            return;
        }
        if (key >= '0' && key <= '9') {
            if (input.size() < 6) input += char(key);
            return;
        }
        auto options = choices();
        if (key == '\n') {
            if (page == Results) {
                if (input.size() == 1 && input[0] <= '8') resultKey(input[0]);
                else message = "无效选项";
            } else if (options.empty()) {
                int value = numberOf(input);
                if (input.empty() && page == People) value = people;
                if (input.empty() && page == Threads) value = min(threads, pendingPeople);
                enterNumber(value);
            } else {
                int n = input.empty() ? options[cursor].first : numberOf(input);
                auto it = find_if(options.begin(), options.end(), [n](const Option& o){ return o.first == n; });
                if (it != options.end()) choose(n);
                else message = "无效选项";
            }
            input.clear();
            return;
        }
        if (key != Up && key != Down && key != Left && key != Right) return;
        if (page == Home && (key == Left || key == Right)) {
            go(key == Left ? Buy : Test);
        } else if ((page == Buy || page == Test) && (key == Left || key == Right)) {
            go(page == Buy ? Test : Buy);
        } else if (!options.empty()) {
            int n = int(options.size());
            cursor = (cursor + n + (key == Up || key == Left ? -1 : 1)) % n;
            input.clear();
        } else if (page == People || page == Threads) {
            int value = input.empty() ? (page == People ? people : min(threads, pendingPeople)) : numberOf(input);
            auto values = presets();
            if (key == Up || key == Right) {
                auto it = upper_bound(values.begin(), values.end(), value);
                input = to_string(it == values.end() ? values.front() : *it);
            } else {
                auto it = lower_bound(values.begin(), values.end(), value);
                input = to_string(it == values.begin() ? values.back() : *prev(it));
            }
        }
    }

    void drawCommands() const {
        auto matches = matching();
        int count = int(matches.size());
        int first = max(0, commandIndex - 5);
        cout << "命令    ↑↓ 选择    Tab 补全    回车执行    Esc 关闭\n\n";
        for (int i = first; i < min(first + 6, count); ++i) {
            cout << (i == commandIndex ? "\033[1;36m > " : "   ")
                 << left << setw(14) << ("/" + matches[i].name) << matches[i].label
                 << "\033[0m\n";
        }
        if (!count) cout << "   没有匹配的命令\n";
        else if (count > 6) cout << "   " << commandIndex+1 << " / " << count << '\n';
        if (!message.empty()) cout << message << '\n';
        cout << "\n/" << input;
    }

    void drawLock(bool enabled) const {
        cout << "互斥锁保护  " << (enabled ? "\033[1;32m[已开启]" : "\033[1;31m[已关闭]")
             << "\033[0m    L " << (page == Results ? "切换并重跑" : "切换") << '\n';
    }

    void drawResults() const {
        const auto& c = race->counts;
        drawLock(race->useLock);
        cout << "G01    " << race->people << " 人    共 " << race->seats << " 个座位    "
             << race->threads << " 个线程";
        cout << "    " << fixed << setprecision(2) << race->milliseconds << " 毫秒";
        cout << (race->useLock ? "\n成功 " : "\n模拟出票 ") << c.sold << " 人    无票 "
             << race->people-c.sold << " 人    分段共用 " << c.reused << " 座    "
             << (c.oversold ? "\033[1;31m" : "\033[1;32m")
             << "重复售票 " << c.oversold << " 张\033[0m\n";
        if (race->presold && c.oversold)
            cout << "\033[1;31m开抢前余票 1 张    " << race->seats << " 号座同时分给 "
                 << c.sold << " 人\033[0m\n";
        if (race->winner) cout << "开抢前余票 1 张    购票成功：用户" << race->winner << "  " << race->replies[race->winner-1].seatNumber << " 号座\n";
        cout << "\n  用户编号   乘车区间            结果    票号    座位号  同座核验\n";
        int first = cursor / pageSize * pageSize;
        if (rows.empty()) cout << "  无匹配订单\n";
        for (int i = first; i < min(first + pageSize, int(rows.size())); ++i) {
            bool conflict = c.conflictWith[rows[i]] != 0;
            if (conflict) cout << "\033[1;31m";
            else if (i == cursor) cout << "\033[1;36m";
            cout << (i == cursor ? "> " : "  ");
            race->printRow(rows[i]);
            cout << "\033[0m";
        }
        int pages = max(1, (int(rows.size()) + pageSize - 1) / pageSize);
        cout << "\n共 " << rows.size() << " 条    第 " << cursor/pageSize+1 << " / " << pages << " 页\n"
             << "[1] 下一页   [2] 上一页   [3] 查用户   [4] 查座位\n"
             << "[5] 已出票   [6] 分段共用 [7] 冲突用户 [8] 全部   [0] 返回\n"
             << "↑↓ 选行   ←→ 翻页   回车查看同座订单   / 命令";
    }

    void draw() {
        pageSize = clamp(terminalRows() - 15, 2, 12);
        cout << "\033[H\033[2J\033[1mrailtest   高铁订票\033[0m\n\n";
        if (search) {
            drawCommands();
            cout << flush;
            return;
        }
        if (inForm()) { drawForm(); cout << flush; return; }
        if (page == Buy || page == Test)
            cout << (page == Buy ? "乘客购票" : "并发抢票测试") << "\n\n";
        switch (page) {
            case Home: cout << "/sample  载入两车示例\n\n"; break;
            case Buy: cout << "合肥南 -> 巢湖东 -> 芜湖\n\n"; break;
            case Origin: cout << "出发站\n\n"; break;
            case Destination: cout << route1[counter->trip.from].name << " 出发  /  到达站\n\n"; break;
            case Confirm: cout << counter->journey() << "   余票 "
                               << counter->selectedTrain().availableSeats(counter->trip.from, counter->trip.to).size()
                               << " 张\n\n"; break;
            case Test:
                drawLock(useLock);
                cout << "G01    " << testSeats << " 个座位    " << people << " 人    " << threads << " 个线程\n\n";
                break;
            case People: cout << "购票人数（2 - 10000）    当前 " << people; break;
            case Threads: cout << "线程数（1 - " << min(32,pendingPeople) << "）    当前 "
                               << min(threads,pendingPeople); break;
            case UserQuery: cout << "用户编号（1 - " << race->people << "）"; break;
            case SeatQuery: cout << "座位号（1 - " << race->seats << "）"; break;
            case Results: drawResults(); break;
            default: break;
        }
        auto options = choices();
        for (int i = 0; i < int(options.size()); ++i) {
            cout << (i == cursor ? "\033[1;36m > " : "   ")
                 << '[' << options[i].first << "] " << options[i].second << "\033[0m\n";
        }
        if (!message.empty()) cout << "\n" << message << '\n';
        if (page == Buy && !counter->history.empty()) {
            cout << "\n已购车票\n";
            for (const string& ticket : counter->history) cout << ticket << '\n';
        }
        if (page == People || page == Threads) cout << "\n\n←→ 常用值   回车确认   Esc 返回";
        if (page == UserQuery || page == SeatQuery) cout << "   回车查询   Esc 返回";
        if (!options.empty()) {
            cout << "\n↑↓ 选择   ";
            if (page == Home) cout << "← 购票   → 抢票   ";
            if (page == Buy || page == Test) cout << "←→ 切换页面   ";
            cout << "回车确认   / 命令   Esc " << (page == Home ? "退出" : "返回");
        }
        cout << "\n> " << input << flush;
    }
};

int main(int argc, char* argv[]) {
    try {
        string option = argc > 1 ? argv[1] : "";
        bool interactive = argc == 1;
        Terminal terminal(interactive);
        if (interactive) {
            App app;
            while (!app.quit) {
                app.draw();
                app.handle(readKey());
            }
        } else if (argc == 2 && option == "--version") {
            cout << "railtest 1.1.0\n";
        } else if (argc == 2 && option == "--demo") {
            demo();
        } else if (argc == 2 && option == "--bench") {
            benchmark();
        } else if (argc == 2 && option == "--segments") {
            segmentTest();
        } else {
            cerr << "用法：railtest [--demo | --bench | --segments | --version]\n";
            return 1;
        }
    } catch (const exception& error) {
        cerr << "运行失败：" << error.what() << '\n';
        return 1;
    }
    return 0;
}
