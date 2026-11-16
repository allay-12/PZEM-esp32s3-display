package com.nilm;

import com.google.gson.JsonObject;
import com.google.gson.JsonParser;
import org.jfree.chart.ChartFactory;
import org.jfree.chart.ChartPanel;
import org.jfree.chart.JFreeChart;
import org.jfree.chart.labels.StandardXYToolTipGenerator;
import org.jfree.chart.plot.ValueMarker;
import org.jfree.chart.plot.XYPlot;
import org.jfree.chart.renderer.xy.XYLineAndShapeRenderer;
import org.jfree.data.time.Millisecond;
import org.jfree.data.time.TimeSeries;
import org.jfree.data.time.TimeSeriesCollection;

import javax.swing.*;
import java.awt.*;
import java.io.BufferedReader;
import java.io.File;
import java.io.PrintWriter;
import java.io.InputStreamReader;
import java.net.ServerSocket;
import java.net.Socket;
import java.text.DecimalFormat;
import java.text.SimpleDateFormat;
import java.util.Date;

public class WaveformApp extends JFrame {

    private static final int PORT = 8080;

    private TimeSeries powerSeries;
    private JLabel voltageLabel;
    private JLabel currentLabel;
    private JLabel powerLabel;

    private JSpinner thresholdSpinner;
    private JCheckBox alarmToggleBox;
    private ValueMarker alarmMarker;

    private JCheckBox recordToggleBox;
    private static final String CSV_FILE_NAME = "NILM_History_Data.csv";

    private long lastUpdateTime = 0;

    public WaveformApp() {
        setTitle("NILM 实时电能监测仪表盘 (Pro 旗舰版)");
        setSize(1150, 750); // 稍微加宽一点窗口，给新按钮腾出空间
        setDefaultCloseOperation(JFrame.EXIT_ON_CLOSE);
        setLocationRelativeTo(null);
        setLayout(new BorderLayout());

        // 1. 初始化波形图
        powerSeries = new TimeSeries("实时功率 (W)");
        powerSeries.setMaximumItemCount(120);
        TimeSeriesCollection dataset = new TimeSeriesCollection();
        dataset.addSeries(powerSeries);

        JFreeChart chart = ChartFactory.createTimeSeriesChart(
                "PZEM 实时功率波形", "系统时间", "功率 (W)",
                dataset, true, true, false
        );
        setupChartStyle(chart);

        ChartPanel chartPanel = new ChartPanel(chart);
        chartPanel.setBorder(BorderFactory.createEmptyBorder(15, 15, 15, 15));
        add(chartPanel, BorderLayout.CENTER);

        // 2. 组装底部面板 (包含控制台 + 数据屏)
        JPanel southPanel = new JPanel(new BorderLayout());

        // 2.1 创建控制台面板
        JPanel controlPanel = new JPanel(new FlowLayout(FlowLayout.RIGHT, 15, 10));
        controlPanel.setBackground(new Color(240, 240, 240));

        recordToggleBox = new JCheckBox("记录数据至本地 CSV", false);
        recordToggleBox.setFont(new Font("Microsoft YaHei", Font.BOLD, 14));
        recordToggleBox.setBackground(new Color(240, 240, 240));
        recordToggleBox.setForeground(new Color(192, 57, 43));

        alarmToggleBox = new JCheckBox("开启超限报警", true);
        alarmToggleBox.setFont(new Font("Microsoft YaHei", Font.BOLD, 14));
        alarmToggleBox.setBackground(new Color(240, 240, 240));

        JLabel spinnerLabel = new JLabel("报警阈值 (W): ");
        spinnerLabel.setFont(new Font("Microsoft YaHei", Font.BOLD, 14));

        thresholdSpinner = new JSpinner(new SpinnerNumberModel(500.0, 0.0, 10000.0, 10.0));
        thresholdSpinner.setFont(new Font("Microsoft YaHei", Font.BOLD, 16));
        thresholdSpinner.addChangeListener(e -> {
            double newValue = (Double) thresholdSpinner.getValue();
            alarmMarker.setValue(newValue);
        });

        // --- 新增：清空历史记录按钮 ---
        JButton clearButton = new JButton("清空历史");
        clearButton.setFont(new Font("Microsoft YaHei", Font.BOLD, 14));
        clearButton.setForeground(Color.WHITE);
        clearButton.setBackground(new Color(231, 76, 60)); // 红色按钮更显眼
        clearButton.setFocusPainted(false);
        // 绑定点击事件
        clearButton.addActionListener(e -> verifyAndClearHistory());

        // 将所有控件加入控制台
        controlPanel.add(recordToggleBox);
        controlPanel.add(alarmToggleBox);
        controlPanel.add(spinnerLabel);
        controlPanel.add(thresholdSpinner);
        controlPanel.add(clearButton); // 加上新按钮

        // 2.2 创建大字号实时数据屏
        JPanel dataPanel = new JPanel(new GridLayout(1, 3));
        dataPanel.setBackground(new Color(44, 62, 80));
        dataPanel.setBorder(BorderFactory.createEmptyBorder(20, 20, 20, 20));

        voltageLabel = createDataLabel("电压 (U): -- V", new Color(231, 76, 60));
        currentLabel = createDataLabel("电流 (I): -- A", new Color(52, 152, 219));
        powerLabel   = createDataLabel("功率 (P): -- W", new Color(46, 204, 113));

        dataPanel.add(voltageLabel);
        dataPanel.add(currentLabel);
        dataPanel.add(powerLabel);

        southPanel.add(controlPanel, BorderLayout.NORTH);
        southPanel.add(dataPanel, BorderLayout.SOUTH);
        add(southPanel, BorderLayout.SOUTH);

        // 3. 启动检查
        filterAndKeepOnlyAlarms(); // 启动时净化
        initCSVFile();             // 确保表头存在
        new Thread(this::startTcpServer).start(); // 启动通信
    }

    // --- 新增：密码校验与清空逻辑 ---
    private void verifyAndClearHistory() {
        String clearHistoryPassword = System.getenv("PZEM_HISTORY_PASSWORD");
        if (clearHistoryPassword == null || clearHistoryPassword.isEmpty()) {
            JOptionPane.showMessageDialog(this, "请设置环境变量 PZEM_HISTORY_PASSWORD 后重启程序。",
                    "未设置清空历史密码", JOptionPane.INFORMATION_MESSAGE);
            return;
        }


        // 创建密码输入框（输入时显示为密文）
        JPasswordField passwordField = new JPasswordField();
        passwordField.setFont(new Font("Microsoft YaHei", Font.PLAIN, 16));
        Object[] message = {
            "执行此操作将永久删除所有本地 CSV 数据。\n请输入管理员密码继续:", passwordField
        };

        // 弹窗询问
        int option = JOptionPane.showConfirmDialog(this, message, "🔒 验证管理员权限",
                JOptionPane.OK_CANCEL_OPTION, JOptionPane.WARNING_MESSAGE);

        if (option == JOptionPane.OK_OPTION) {
            String inputPwd = new String(passwordField.getPassword());
            if (clearHistoryPassword.equals(inputPwd)) {
                // 密码正确，执行清空
                clearCSVFile();
                JOptionPane.showMessageDialog(this, "✅ 历史记录已成功清空！", "操作成功", JOptionPane.INFORMATION_MESSAGE);
            } else {
                // 密码错误
                JOptionPane.showMessageDialog(this, "❌ 密码错误，拒绝操作！", "权限不足", JOptionPane.ERROR_MESSAGE);
            }
        }
    }

    // --- 新增：重置 CSV 文件的底层方法 ---
    private void clearCSVFile() {
        File file = new File(CSV_FILE_NAME);
        try (PrintWriter out = new PrintWriter(new java.io.OutputStreamWriter(new java.io.FileOutputStream(file, false), "UTF-8"))) {
            out.print('\ufeff'); // 重新写入 BOM 头
            out.println("系统时间,电压(V),电流(A),功率(W),报警状态"); // 重新写入表头
        } catch (Exception e) {
            System.err.println("❌ 清空 CSV 失败: " + e.getMessage());
        }
    }

    private JLabel createDataLabel(String text, Color color) {
        JLabel label = new JLabel(text, SwingConstants.CENTER);
        label.setFont(new Font("Microsoft YaHei", Font.BOLD, 22));
        label.setForeground(color);
        label.setOpaque(false);
        return label;
    }

    private void setupChartStyle(JFreeChart chart) {
        Font titleFont = new Font("Microsoft YaHei", Font.BOLD, 26);
        Font axisFont = new Font("Microsoft YaHei", Font.PLAIN, 16);

        chart.getTitle().setFont(titleFont);
        chart.getLegend().setItemFont(axisFont);
        chart.getLegend().setBorder(0, 0, 0, 0);

        XYPlot plot = chart.getXYPlot();
        plot.setBackgroundPaint(Color.WHITE);
        plot.setDomainGridlinePaint(new Color(230, 230, 230));
        plot.setRangeGridlinePaint(new Color(230, 230, 230));
        plot.setOutlineVisible(false);

        plot.getDomainAxis().setLabelFont(axisFont);
        plot.getDomainAxis().setTickLabelFont(axisFont);
        plot.getRangeAxis().setLabelFont(axisFont);
        plot.getRangeAxis().setTickLabelFont(axisFont);

        XYLineAndShapeRenderer renderer = new XYLineAndShapeRenderer(true, true);
        renderer.setSeriesPaint(0, new Color(46, 204, 113));
        renderer.setSeriesStroke(0, new BasicStroke(2.5f));

        renderer.setDefaultToolTipGenerator(new StandardXYToolTipGenerator(
                "【功率】 时间: {1} => 数值: {2} W",
                new SimpleDateFormat("HH:mm:ss"),
                new DecimalFormat("0.0")
        ));
        plot.setRenderer(renderer);

        alarmMarker = new ValueMarker(500.0);
        alarmMarker.setPaint(new Color(231, 76, 60, 200));
        alarmMarker.setStroke(new BasicStroke(2.0f, BasicStroke.CAP_ROUND, BasicStroke.JOIN_ROUND, 1.0f, new float[]{10.0f, 6.0f}, 0.0f));
        plot.addRangeMarker(alarmMarker);
    }

    private void initCSVFile() {
        File file = new File(CSV_FILE_NAME);
        if (!file.exists()) {
            try (PrintWriter out = new PrintWriter(new java.io.OutputStreamWriter(new java.io.FileOutputStream(file, true), "UTF-8"))) {
                out.print('\ufeff');
                out.println("系统时间,电压(V),电流(A),功率(W),报警状态");
            } catch (Exception e) {
                System.err.println("❌ 初始化 CSV 失败: " + e.getMessage());
            }
        }
    }

    private void saveDataToCSV(double v, double c, double p, boolean isAlarming) {
        try (PrintWriter out = new PrintWriter(new java.io.OutputStreamWriter(new java.io.FileOutputStream(CSV_FILE_NAME, true), "UTF-8"))) {
            String currentTime = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss").format(new Date());
            String alarmStr = isAlarming ? "超限警告" : "正常";
            String dataLine = String.format("%s,%.2f,%.3f,%.1f,%s", currentTime, v, c, p, alarmStr);
            out.println(dataLine);
        } catch (Exception e) {
            System.err.println("⚠️ 写入 CSV 失败");
        }
    }

    private void filterAndKeepOnlyAlarms() {
        File file = new File(CSV_FILE_NAME);
        if (!file.exists()) return;

        java.util.List<String> alarmLines = new java.util.ArrayList<>();
        try (BufferedReader reader = new BufferedReader(new java.io.InputStreamReader(new java.io.FileInputStream(file), "UTF-8"))) {
            String line;
            reader.readLine();
            while ((line = reader.readLine()) != null) {
                if (line.contains("超限警告")) {
                    alarmLines.add(line);
                }
            }
        } catch (Exception e) {
            System.err.println("⏳ 读取历史 CSV 失败: " + e.getMessage());
            return;
        }

        try (PrintWriter out = new PrintWriter(new java.io.OutputStreamWriter(new java.io.FileOutputStream(file, false), "UTF-8"))) {
            out.print('\ufeff');
            out.println("系统时间,电压(V),电流(A),功率(W),报警状态");
            for (String alarmLine : alarmLines) {
                out.println(alarmLine);
            }
            System.out.println("🧹 CSV 启动净化完成！已清除正常历史，成功保留 " + alarmLines.size() + " 条报警记录。");
        } catch (Exception e) {
            System.err.println("❌ 覆写净化 CSV 失败: " + e.getMessage());
        }
    }

    private void startTcpServer() {
        try (ServerSocket serverSocket = new ServerSocket(PORT)) {
            System.out.println("✅ TCP 服务器已启动！监听端口: " + PORT);
            while (true) {
                Socket clientSocket = serverSocket.accept();
                System.out.println("🔗 新设备接入! IP: " + clientSocket.getInetAddress().getHostAddress());
                new Thread(() -> handleClient(clientSocket)).start();
            }
        } catch (Exception e) {
            System.err.println("❌ 服务器异常: " + e.getMessage());
        }
    }

    private void handleClient(Socket clientSocket) {
        try (BufferedReader in = new BufferedReader(new InputStreamReader(clientSocket.getInputStream()))) {
            String line;
            while ((line = in.readLine()) != null) {
                try {
                    JsonObject json = JsonParser.parseString(line).getAsJsonObject();

                    double v = json.has("voltage") ? json.get("voltage").getAsDouble() : 0.0;
                    double c = json.has("current") ? json.get("current").getAsDouble() : 0.0;
                    double p = json.has("power")   ? json.get("power").getAsDouble()   : 0.0;

                    // 调试信息：打印接收到的原始行及解析出的数值，便于排查绘图未更新的原因
                    System.out.println("📥 接收到: " + line);
                    System.out.println(String.format("🔍 解析 -> voltage=%.3f, current=%.6f, power=%.3f", v, c, p));

                    long currentTime = System.currentTimeMillis();

                    if (currentTime - lastUpdateTime >= 1000) {
                        lastUpdateTime = currentTime;

                        SwingUtilities.invokeLater(() -> {
                            powerSeries.addOrUpdate(new Millisecond(), p);
                            voltageLabel.setText(String.format("电压 (U): %.2f V", v));
                            currentLabel.setText(String.format("电流 (I): %.3f A", c));

                            boolean isAlarmEnabled = alarmToggleBox.isSelected();
                            double currentThreshold = (Double) thresholdSpinner.getValue();
                            boolean isAlarming = isAlarmEnabled && p >= currentThreshold;

                            if (isAlarming) {
                                powerLabel.setOpaque(true);
                                powerLabel.setBackground(new Color(231, 76, 60));
                                powerLabel.setForeground(Color.WHITE);
                                powerLabel.setText(String.format("⚠️ 负载超限: %.1f W", p));
                                Toolkit.getDefaultToolkit().beep();
                            } else {
                                powerLabel.setOpaque(false);
                                powerLabel.setBackground(new Color(44, 62, 80));
                                powerLabel.setForeground(new Color(46, 204, 113));
                                powerLabel.setText(String.format("功率 (P): %.1f W", p));
                            }

                            if (recordToggleBox.isSelected()) {
                                new Thread(() -> saveDataToCSV(v, c, p, isAlarming)).start();
                            }
                        });
                    }
                } catch (Exception e) {
                    System.err.println("⚠️ 数据解析跳过: " + line);
                    e.printStackTrace();
                }
            }
        } catch (Exception e) {
            System.err.println("❌ 连接断开");
        }
    }

    public static void main(String[] args) {
        SwingUtilities.invokeLater(() -> {
            WaveformApp app = new WaveformApp();
            app.setVisible(true);
        });
    }
}