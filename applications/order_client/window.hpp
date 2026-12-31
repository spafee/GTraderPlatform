#pragma once
#include <QWidget>
#include <memory>

class OrderWindow final : public QWidget {
public:
  explicit OrderWindow(QWidget* parent = nullptr);
  ~OrderWindow() override;
private:
  struct Ui;
  std::unique_ptr<Ui> ui;
};
